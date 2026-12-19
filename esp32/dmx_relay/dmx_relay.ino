/*
  DMX 1-channel relay with Wi-Fi web page — ESP32 + RS-485 transceiver + relay
  -----------------------------------------------------------------------------
  One firmware for both units. Set UNIT_TYPE (and optionally DEFAULT_DMX_ADDRESS)
  before the first USB flash. Everything else can be changed on the web page.

    Fog unit:        UNIT_TYPE = UNIT_FOG
      - relay wired across the fog machine remote's fire button
      - relay OFF on DMX signal loss
      - any continuous firing is cut at MAX_ON_MS (re-arms when request drops)
      - button: press = one fog burst of FOG_SHOT_MS, press again = stop early

    Blacklight unit: UNIT_TYPE = UNIT_LIGHT
      - relay switches the light's mains LIVE wire
      - keeps last state on DMX signal loss
      - button: press = toggle on/off ("last action wins" against DMX)

  WEB PAGE
    First boot (no Wi-Fi saved): the unit creates its own network
        "<name>-setup", password AP_PASSWORD (below). Connect and open
        http://192.168.4.1 — enter your home Wi-Fi under "Wi-Fi".
    After that: http://dmx-fog.local or http://dmx-blacklight.local
        (or the IP shown in the Serial Monitor / your router).
    If the home Wi-Fi can't be reached for 20 s at boot (or 60 s later on),
        the setup network comes back automatically.
    Login: user "admin", password DEFAULT_ADMIN_PASS until you change it.

  WIRELESS UPDATES
    Arduino IDE: Sketch > Export Compiled Binary, then on the web page
    "Firmware update" > choose the .bin. The relay is forced off during the update.
    Export one .bin per unit (UNIT_FOG and UNIT_LIGHT). A .bin built for the other
    unit, or one without a unit tag (older than 2.2.0), is refused and the current
    firmware keeps running.
    Arduino IDE > Tools > Partition Scheme: "Minimal SPIFFS (1.9MB APP with OTA)"
    (set once, on the first USB flash).

  FACTORY RESET
    Hold the BOOT button for 10 s: clears Wi-Fi, name, channel and password.

  LEDs:
    POWER   heartbeat (brief off every 3 s) = running, connected to Wi-Fi
            slow blink (1 Hz)               = setup network active
            fast blink (4 Hz)               = connecting to Wi-Fi
    DMX     on = valid DMX signal, off = no signal
    OUTPUT  on = relay on, fast blink = fog cut by max on-time

  Library: esp_dmx by someweisguy (Library Manager: "esp_dmx", v4.x)
  Board:   any ESP32 dev board (4 MB flash), Arduino-ESP32 core 2.0.3 or newer

  Wiring:
    RS-485 module RO      -> GPIO 16
    RS-485 module DI      -> GPIO 17
    RS-485 module DE + RE -> GPIO 21 (or tie both to GND, receive only)
    Relay module IN       -> GPIO 26
    Push button           -> GPIO 13 and GND (internal pull-up, no resistor needed)
    LED POWER  (+330 ohm) -> GPIO 25
    LED DMX    (+330 ohm) -> GPIO 32
    LED OUTPUT (+330 ohm) -> GPIO 33
*/

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <Update.h>
#include <esp_dmx.h>

#define FW_VERSION "2.2.0"

// ================= Unit =================
enum UnitType { UNIT_FOG, UNIT_LIGHT };
const UnitType UNIT_TYPE = UNIT_FOG;

// Every build carries this tag saying which unit it was built for ('F' fog, 'L' light).
// A wireless update is only installed if the uploaded .bin carries this unit's tag, so
// the fog unit can't be given black-light firmware (or the other way round).
// Built char by char so only this unit's letter ends up in the binary.
__attribute__((used)) const char UNIT_TAG[] = {
  'D','M','X','R','E','L','A','Y','_','U','N','I','T','=',
  (UNIT_TYPE == UNIT_FOG) ? 'F' : 'L', ';', '\0' };
const size_t UNIT_TAG_PREFIX_LEN = 14;   // "DMXRELAY_UNIT="

// ================= Defaults (changeable on the web page) =================
const uint16_t DEFAULT_DMX_ADDRESS = (UNIT_TYPE == UNIT_FOG) ? 162 : 161;   // fixtures.txt: e1 (smoke) 162, d1 (black light) 161
const char*    DEFAULT_NAME        = (UNIT_TYPE == UNIT_FOG) ? "dmx-fog" : "dmx-blacklight";
const char*    DEFAULT_ADMIN_PASS  = "dmxadmin";   // change it on the web page!
const char*    AP_PASSWORD         = "dmxsetup";   // setup network password (min 8 chars)

// ================= DMX =================
const uint8_t  ON_THRESHOLD   = 140;   // value >= this -> ON
const uint8_t  OFF_THRESHOLD  = 115;   // value <= this -> OFF
const uint32_t SIGNAL_LOSS_MS = 1000;  // no valid DMX for this long = signal lost

// ================= Fog unit only =================
const uint32_t FOG_SHOT_MS = 5000;     // one press = one burst this long
const uint32_t MAX_ON_MS   = 10000;    // hard cap on any continuous firing

// ================= Button =================
enum ButtonType { BTN_PUSH, BTN_TOUCH_MODULE, BTN_TOUCH_PAD };
const ButtonType BUTTON_TYPE = BTN_PUSH;
const float      TOUCH_PAD_SENSITIVITY = 0.7;
const uint32_t   DEBOUNCE_MS = 40;

// ================= Relay =================
const bool RELAY_ACTIVE_LOW = true;    // most relay modules are active-low

// ================= Wi-Fi timing =================
const uint32_t WIFI_CONNECT_TIMEOUT_MS = 20000;   // at boot, before setup network
const uint32_t WIFI_LOST_TIMEOUT_MS    = 60000;   // connection lost later
const uint32_t AP_RETRY_HOME_MS        = 300000;  // from setup network, retry home Wi-Fi

// ================= Pins =================
const int PIN_DMX_RX     = 16;
const int PIN_DMX_TX     = 17;
const int PIN_DMX_EN     = 21;
const int PIN_RELAY      = 26;
const int PIN_BUTTON     = 13;
const int PIN_BOOT       = 0;
const int PIN_LED_POWER  = 25;
const int PIN_LED_DMX    = 32;
const int PIN_LED_OUTPUT = 33;

const dmx_port_t DMX_PORT = DMX_NUM_1;

// ================= Settings (stored in flash) =================
struct Settings {
  uint16_t dmxAddress;
  String   name;
  bool     buttonEnabled;
  String   ssid;
  String   wifiPass;
  String   adminPass;
  bool     staticIp;      // false = DHCP
  String   ip, gw, mask, dns;
} cfg;

Preferences prefs;
WebServer   server(80);

// ================= Button helper =================
struct Button {
  bool stable = false, last = false;
  uint32_t changedMs = 0;
  bool pressed(bool raw, uint32_t now) {
    if (raw != last) { last = raw; changedMs = now; }
    if (now - changedMs >= DEBOUNCE_MS && stable != last) {
      stable = last;
      return stable;
    }
    return false;
  }
};

// ================= State =================
uint8_t  dmxData[DMX_PACKET_SIZE];
uint8_t  level          = 0;
bool     hasSignal      = false;
uint32_t lastGoodMs     = 0;
bool     dmxRequest     = false;
bool     prevDmxRequest = false;

bool     relayOn        = false;
uint32_t onSinceMs      = 0;

bool     shotActive     = false;    // fog
uint32_t shotStartMs    = 0;
bool     lockedOut      = false;
bool     lightState     = false;    // blacklight

Button   btnPanel;
bool     bootDown       = false;
uint32_t bootDownMs     = 0;
uint32_t touchBaseline  = 0;

bool     webPressPending = false;
uint32_t restartAtMs     = 0;
bool     otaActive       = false;
bool     otaAuthorized   = false;
String   otaError;                 // why the last update was refused ("" = no reason)
char     otaFoundUnit    = 0;      // unit letter found in the upload ('F' / 'L'), 0 = none yet
bool     otaTagConflict  = false;  // upload carried both letters
uint8_t  otaTagMatch     = 0;      // tag scanner: bytes of the tag matched so far
char     otaTagCandidate = 0;

enum WifiState { WF_CONNECTING, WF_STA, WF_AP };
WifiState wfState    = WF_AP;
uint32_t  wifiStateMs = 0;
uint32_t  wifiLostMs  = 0;

// ================= Settings storage =================
void loadSettings() {
  prefs.begin("dmxrelay", true);
  cfg.dmxAddress    = prefs.getUShort("addr", DEFAULT_DMX_ADDRESS);
  cfg.name          = prefs.getString("name", DEFAULT_NAME);
  cfg.buttonEnabled = prefs.getBool("btn", true);
  cfg.ssid          = prefs.getString("ssid", "");
  cfg.wifiPass      = prefs.getString("wpass", "");
  cfg.adminPass     = prefs.getString("apass", DEFAULT_ADMIN_PASS);
  cfg.staticIp      = prefs.getBool("sip", false);
  cfg.ip            = prefs.getString("ip", "");
  cfg.gw            = prefs.getString("gw", "");
  cfg.mask          = prefs.getString("mask", "255.255.255.0");
  cfg.dns           = prefs.getString("dns", "");
  prefs.end();
  if (cfg.dmxAddress < 1 || cfg.dmxAddress > 512) cfg.dmxAddress = DEFAULT_DMX_ADDRESS;
}

// Flash writes pause the CPU cache, so the DMX driver is paused around them
void saveSettings() {
  dmx_driver_disable(DMX_PORT);
  prefs.begin("dmxrelay", false);
  prefs.putUShort("addr", cfg.dmxAddress);
  prefs.putString("name", cfg.name);
  prefs.putBool("btn", cfg.buttonEnabled);
  prefs.putString("ssid", cfg.ssid);
  prefs.putString("wpass", cfg.wifiPass);
  prefs.putString("apass", cfg.adminPass);
  prefs.putBool("sip", cfg.staticIp);
  prefs.putString("ip", cfg.ip);
  prefs.putString("gw", cfg.gw);
  prefs.putString("mask", cfg.mask);
  prefs.putString("dns", cfg.dns);
  prefs.end();
  dmx_driver_enable(DMX_PORT);
}

// ================= Relay =================
void setRelay(bool on, uint32_t now) {
  if (on && !relayOn) onSinceMs = now;
  if (on != relayOn) {
    Serial.printf("[%lu ms] relay %s (DMX level %u)\n", now, on ? "ON" : "OFF", level);
  }
  relayOn = on;
  digitalWrite(PIN_RELAY, (on ^ RELAY_ACTIVE_LOW) ? HIGH : LOW);
}

void factoryReset() {
  Serial.println("Factory reset");
  setRelay(false, millis());
  dmx_driver_disable(DMX_PORT);
  prefs.begin("dmxrelay", false);
  prefs.clear();
  prefs.end();
  delay(200);
  ESP.restart();
}

// ================= Button =================
bool readPanelButton() {
  switch (BUTTON_TYPE) {
    case BTN_PUSH:         return digitalRead(PIN_BUTTON) == LOW;
    case BTN_TOUCH_MODULE: return digitalRead(PIN_BUTTON) == HIGH;
    case BTN_TOUCH_PAD:    return touchRead(PIN_BUTTON) < touchBaseline * TOUCH_PAD_SENSITIVITY;
  }
  return false;
}

// Same action for the panel button, a short BOOT press and the web page
void handlePress(const char* source, uint32_t now) {
  if (UNIT_TYPE == UNIT_FOG) {
    if (shotActive) {
      shotActive = false;
      Serial.printf("Fog burst cancelled (%s)\n", source);
    } else if (!lockedOut) {
      shotActive  = true;
      shotStartMs = now;
      Serial.printf("Fog burst started (%s)\n", source);
    }
  } else {
    lightState = !lightState;
    Serial.printf("Blacklight %s (%s)\n", lightState ? "ON" : "OFF", source);
  }
}

// ================= Wi-Fi =================
void startStation() {
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(cfg.name.c_str());
  if (cfg.staticIp) {
    IPAddress ip, gw, mask, dns;
    if (ip.fromString(cfg.ip) && gw.fromString(cfg.gw) && mask.fromString(cfg.mask)) {
      if (!dns.fromString(cfg.dns)) dns = gw;
      WiFi.config(ip, gw, mask, dns);
      Serial.printf("Using fixed IP %s\n", cfg.ip.c_str());
    }
  }
  WiFi.begin(cfg.ssid.c_str(), cfg.wifiPass.c_str());
  wfState = WF_CONNECTING;
  wifiStateMs = millis();
  Serial.printf("Connecting to Wi-Fi \"%s\"...\n", cfg.ssid.c_str());
}

void startSetupAP() {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_AP);
  String apName = cfg.name + "-setup";
  WiFi.softAP(apName.c_str(), AP_PASSWORD);
  wfState = WF_AP;
  wifiStateMs = millis();
  Serial.printf("Setup network \"%s\" active - open http://%s\n",
                apName.c_str(), WiFi.softAPIP().toString().c_str());
}

void wifiLoop(uint32_t now) {
  switch (wfState) {
    case WF_CONNECTING:
      if (WiFi.status() == WL_CONNECTED) {
        wfState = WF_STA;
        Serial.printf("Wi-Fi connected - http://%s.local or http://%s\n",
                      cfg.name.c_str(), WiFi.localIP().toString().c_str());
      } else if (now - wifiStateMs > WIFI_CONNECT_TIMEOUT_MS) {
        Serial.println("Wi-Fi connection failed");
        startSetupAP();
      }
      break;
    case WF_STA:
      if (WiFi.status() == WL_CONNECTED) {
        wifiLostMs = 0;
      } else {
        if (!wifiLostMs) wifiLostMs = now;   // ESP keeps reconnecting meanwhile
        if (now - wifiLostMs > WIFI_LOST_TIMEOUT_MS) {
          Serial.println("Wi-Fi lost for too long");
          wifiLostMs = 0;
          startSetupAP();
        }
      }
      break;
    case WF_AP:
      // Retry the home network now and then, but never while someone is
      // connected to the setup network
      if (cfg.ssid.length() && WiFi.softAPgetStationNum() == 0 &&
          now - wifiStateMs > AP_RETRY_HOME_MS) {
        startStation();
      }
      break;
  }
}

// ================= Web pages =================
const char INDEX_HTML[] PROGMEM = R"rawliteral(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>DMX relay</title>
<style>
:root{color-scheme:light dark;--b:#8885}
body{font-family:system-ui,sans-serif;max-width:480px;margin:0 auto;padding:16px}
h1{font-size:20px;margin:0 0 12px}
.card{border:1px solid var(--b);border-radius:10px;padding:12px 14px;margin-bottom:12px}
.row{display:flex;justify-content:space-between;padding:4px 0}
.dot{display:inline-block;width:10px;height:10px;border-radius:50%;margin-right:6px;background:#888}
.on{background:#2a2}.warn{background:#d80}.bad{background:#c33}
button{font-size:16px;padding:10px 14px;border-radius:8px;border:1px solid var(--b);width:100%;margin-top:6px;cursor:pointer}
.big{font-size:18px;padding:14px}
input{font-size:16px;padding:8px;width:100%;box-sizing:border-box;margin:2px 0 8px;border-radius:6px;border:1px solid var(--b)}
input[type=checkbox]{width:auto;margin-right:6px}
small{opacity:.7}
</style></head><body>
<h1 id="title">DMX relay</h1>
<div class="card">
<div class="row"><span>DMX signal</span><span><i id="sigDot" class="dot"></i><b id="sig">-</b></span></div>
<div class="row"><span>DMX channel</span><b id="addr">-</b></div>
<div class="row"><span>Channel value</span><b id="level">-</b></div>
<div class="row"><span>Output</span><span><i id="outDot" class="dot"></i><b id="out">-</b></span></div>
<button id="press" class="big" onclick="post('/api/press')">-</button>
</div>
<div class="card"><b>Settings</b><br><br>
<label>DMX channel (1-512)</label><input id="fAddr" type="number" min="1" max="512">
<label>Device name <small>(a-z, 0-9, -)</small></label><input id="fName" maxlength="24">
<label><input id="fBtn" type="checkbox">Physical button enabled</label><br><br>
<label>New admin password <small>(min 8, empty = keep)</small></label><input id="fPass" type="password">
<button onclick="saveSettings()">Save settings</button>
</div>
<div class="card"><b>Wi-Fi</b><br><small id="wifi">-</small><br><br>
<label>Network name (SSID)</label><input id="fSsid" maxlength="32">
<label>Password</label><input id="fWpass" type="password" maxlength="63">
<button onclick="saveWifi()">Save and reboot</button>
</div>
<div class="card"><b>IP address</b><br><br>
<label><input type="radio" name="ipm" id="ipDhcp" onchange="ipUi()">Automatic (DHCP)</label><br>
<label><input type="radio" name="ipm" id="ipStatic" onchange="ipUi()">Fixed IP</label><br><br>
<div id="ipFields">
<label>IP address</label><input id="fIp" placeholder="192.168.0.50">
<label>Gateway <small>(your router)</small></label><input id="fGw" placeholder="192.168.0.1">
<label>Subnet mask</label><input id="fMask" placeholder="255.255.255.0">
<label>DNS <small>(empty = gateway)</small></label><input id="fDns">
</div>
<button onclick="saveNet()">Save and reboot</button>
</div>
<div class="card"><b>System</b><br><small id="sys">-</small>
<button onclick="location='/update'">Firmware update</button>
<button onclick="if(confirm('Reboot the unit?'))post('/api/reboot')">Reboot</button>
</div>
<p id="msg"></p>
<script>
let loaded=false;const $=id=>document.getElementById(id);
async function post(u,d){try{const r=await fetch(u,{method:'POST',body:d?new URLSearchParams(d):null});
$('msg').textContent=await r.text();}catch(e){$('msg').textContent='Request failed';}refresh();}
function fmt(t){return Math.floor(t/3600)+'h '+Math.floor(t/60)%60+'m';}
async function refresh(){try{const s=await(await fetch('/api/status')).json();const fog=s.unit=='fog';
$('title').textContent=s.name+(fog?' (fog machine)':' (blacklight)');
$('sig').textContent=s.signal?'OK':'No signal';$('sigDot').className='dot '+(s.signal?'on':'bad');
$('addr').textContent=s.addr;$('level').textContent=s.signal?s.level:'-';
let o=s.relay?'ON':'OFF';if(s.shot)o='Firing ('+Math.ceil(s.shotLeft/1000)+' s)';if(s.locked)o='Stopped (max on-time)';
$('out').textContent=o;$('outDot').className='dot '+(s.locked?'warn':s.relay?'on':'');
$('press').textContent=fog?(s.shot?'Stop burst':'Fire burst'):(s.relay?'Turn off':'Turn on');
$('wifi').textContent=s.wifiMode+(s.ssid?' - '+s.ssid:'')+' - '+s.ip+(s.rssi?' ('+s.rssi+' dBm)':'');
$('sys').textContent='Uptime '+fmt(s.uptime)+' - firmware '+s.fw;
if(!loaded){$('fAddr').value=s.addr;$('fName').value=s.name;$('fBtn').checked=s.btn;$('fSsid').value=s.cfgSsid;
$(s.ipMode=='static'?'ipStatic':'ipDhcp').checked=true;
$('fIp').value=s.cfgIp||(s.wifiMode=='Connected'?s.ip:'');$('fGw').value=s.cfgGw||s.curGw;
$('fMask').value=s.cfgMask||s.curMask||'255.255.255.0';$('fDns').value=s.cfgDns;ipUi();loaded=true;}
}catch(e){$('sig').textContent='Unit unreachable';$('sigDot').className='dot bad';}}
function saveSettings(){post('/api/settings',{addr:$('fAddr').value,name:$('fName').value,btn:$('fBtn').checked?1:0,pass:$('fPass').value});$('fPass').value='';}
function saveWifi(){if(confirm('Save Wi-Fi settings and reboot?'))post('/api/wifi',{ssid:$('fSsid').value,pass:$('fWpass').value});}
function ipUi(){$('ipFields').style.display=$('ipStatic').checked?'block':'none';}
function saveNet(){const st=$('ipStatic').checked;
if(!confirm(st?'Use fixed IP '+$('fIp').value+' and reboot?':'Use automatic IP (DHCP) and reboot?'))return;
post('/api/network',{mode:st?'static':'dhcp',ip:$('fIp').value,gw:$('fGw').value,mask:$('fMask').value,dns:$('fDns').value});}
refresh();setInterval(refresh,1000);
</script></body></html>)rawliteral";

const char UPDATE_HTML[] PROGMEM = R"rawliteral(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Firmware update</title>
<style>:root{color-scheme:light dark}body{font-family:system-ui,sans-serif;max-width:480px;margin:0 auto;padding:16px}</style>
</head><body><h1 style="font-size:20px">Firmware update</h1>
<p>In Arduino IDE use <b>Sketch &gt; Export Compiled Binary</b> and upload the <code>.bin</code> file here.
The relay stays off during the update and the unit reboots when it finishes.</p>
<form method="POST" action="/update" enctype="multipart/form-data">
<input type="file" name="fw" accept=".bin"><br><br><button>Upload</button></form>
<p><a href="/">Back</a></p></body></html>)rawliteral";

// ================= Web handlers =================
bool checkAuth() {
  if (server.authenticate("admin", cfg.adminPass.c_str())) return true;
  server.requestAuthentication(BASIC_AUTH, "DMX relay");
  return false;
}

String jsonEscape(const String& s) {
  String out;
  for (char c : s) {
    if (c == '"' || c == '\\') { out += '\\'; out += c; }
    else if ((uint8_t)c >= 0x20) out += c;
  }
  return out;
}

bool validName(const String& n) {
  if (n.length() < 1 || n.length() > 24) return false;
  for (char c : n) {
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
  }
  return true;
}

void handleRoot()   { if (checkAuth()) server.send_P(200, "text/html", INDEX_HTML); }
void handleUpdatePage() { if (checkAuth()) server.send_P(200, "text/html", UPDATE_HTML); }

void handleStatus() {
  if (!checkAuth()) return;
  uint32_t now = millis();
  uint32_t shotLen  = min(FOG_SHOT_MS, MAX_ON_MS);
  uint32_t shotLeft = shotActive ? shotLen - min(shotLen, now - shotStartMs) : 0;

  String ip, ssidShown, mode;
  int rssi = 0;
  if (wfState == WF_AP) {
    ip = WiFi.softAPIP().toString(); ssidShown = cfg.name + "-setup"; mode = "Setup network";
  } else {
    ip = WiFi.localIP().toString(); ssidShown = cfg.ssid;
    mode = (wfState == WF_STA) ? "Connected" : "Connecting";
    if (wfState == WF_STA) rssi = WiFi.RSSI();
  }

  String j = "{";
  j += "\"unit\":\"";   j += (UNIT_TYPE == UNIT_FOG ? "fog" : "light"); j += "\",";
  j += "\"name\":\"";   j += jsonEscape(cfg.name); j += "\",";
  j += "\"addr\":";     j += cfg.dmxAddress; j += ",";
  j += "\"signal\":";   j += hasSignal ? "true" : "false"; j += ",";
  j += "\"level\":";    j += level; j += ",";
  j += "\"relay\":";    j += relayOn ? "true" : "false"; j += ",";
  j += "\"locked\":";   j += lockedOut ? "true" : "false"; j += ",";
  j += "\"shot\":";     j += shotActive ? "true" : "false"; j += ",";
  j += "\"shotLeft\":"; j += shotLeft; j += ",";
  j += "\"btn\":";      j += cfg.buttonEnabled ? "true" : "false"; j += ",";
  j += "\"uptime\":";   j += now / 1000; j += ",";
  j += "\"ip\":\"";     j += ip; j += "\",";
  j += "\"rssi\":";     j += rssi; j += ",";
  j += "\"wifiMode\":\""; j += mode; j += "\",";
  j += "\"ssid\":\"";   j += jsonEscape(ssidShown); j += "\",";
  j += "\"cfgSsid\":\""; j += jsonEscape(cfg.ssid); j += "\",";
  j += "\"ipMode\":\""; j += cfg.staticIp ? "static" : "dhcp"; j += "\",";
  j += "\"cfgIp\":\"";  j += cfg.ip;   j += "\",";
  j += "\"cfgGw\":\"";  j += cfg.gw;   j += "\",";
  j += "\"cfgMask\":\""; j += cfg.mask; j += "\",";
  j += "\"cfgDns\":\""; j += cfg.dns;  j += "\",";
  j += "\"curGw\":\"";  j += (wfState == WF_STA ? WiFi.gatewayIP().toString() : String("")); j += "\",";
  j += "\"curMask\":\""; j += (wfState == WF_STA ? WiFi.subnetMask().toString() : String("")); j += "\",";
  j += "\"fw\":\"" FW_VERSION "\"";
  j += "}";
  server.send(200, "application/json", j);
}

void handlePressApi() {
  if (!checkAuth()) return;
  webPressPending = true;
  server.send(200, "text/plain", "Command sent.");
}

void handleSettingsApi() {
  if (!checkAuth()) return;

  uint16_t newAddr = cfg.dmxAddress;
  String   newName = cfg.name;
  bool     newBtn  = cfg.buttonEnabled;
  String   newPass = cfg.adminPass;

  if (server.hasArg("addr")) {
    long a = server.arg("addr").toInt();
    if (a < 1 || a > 512) { server.send(400, "text/plain", "DMX channel must be 1-512."); return; }
    newAddr = a;
  }
  if (server.hasArg("name")) {
    String n = server.arg("name"); n.trim(); n.toLowerCase();
    if (!validName(n)) { server.send(400, "text/plain", "Name: 1-24 characters, a-z, 0-9 and -."); return; }
    newName = n;
  }
  if (server.hasArg("btn")) newBtn = server.arg("btn") == "1";
  if (server.hasArg("pass") && server.arg("pass").length() > 0) {
    if (server.arg("pass").length() < 8) { server.send(400, "text/plain", "Password must be at least 8 characters."); return; }
    newPass = server.arg("pass");
  }

  bool nameChanged = (newName != cfg.name);
  cfg.dmxAddress = newAddr;
  cfg.name = newName;
  cfg.buttonEnabled = newBtn;
  cfg.adminPass = newPass;
  saveSettings();
  Serial.printf("Settings saved: channel %u, name %s\n", cfg.dmxAddress, cfg.name.c_str());

  if (nameChanged) {
    server.send(200, "text/plain", "Saved. Rebooting to apply the new name - reconnect at http://" + cfg.name + ".local");
    restartAtMs = millis() + 1000;
  } else {
    server.send(200, "text/plain", "Saved.");
  }
}

void handleWifiApi() {
  if (!checkAuth()) return;
  String ssid = server.arg("ssid"), pass = server.arg("pass");
  ssid.trim();
  if (ssid.length() > 32 || pass.length() > 63 || (pass.length() > 0 && pass.length() < 8)) {
    server.send(400, "text/plain", "Invalid Wi-Fi name or password (password: 8-63 characters, or empty for an open network).");
    return;
  }
  cfg.ssid = ssid;
  cfg.wifiPass = pass;
  saveSettings();
  server.send(200, "text/plain", ssid.length()
    ? "Saved. Rebooting and joining \"" + ssid + "\" - then open http://" + cfg.name + ".local"
    : "Wi-Fi cleared. Rebooting into the setup network.");
  restartAtMs = millis() + 1000;
}

void handleNetworkApi() {
  if (!checkAuth()) return;
  if (server.arg("mode") != "static") {
    cfg.staticIp = false;
    saveSettings();
    server.send(200, "text/plain", "Saved. Rebooting with automatic IP (DHCP) - open http://" + cfg.name + ".local");
    restartAtMs = millis() + 1000;
    return;
  }
  IPAddress ip, gw, mask, dns;
  if (!ip.fromString(server.arg("ip")) || !gw.fromString(server.arg("gw")) ||
      !mask.fromString(server.arg("mask"))) {
    server.send(400, "text/plain", "IP address, gateway and subnet mask must be valid (e.g. 192.168.0.50).");
    return;
  }
  String dnsArg = server.arg("dns");
  if (dnsArg.length() && !dns.fromString(dnsArg)) {
    server.send(400, "text/plain", "DNS must be a valid IP address, or empty to use the gateway.");
    return;
  }
  uint32_t m = (uint32_t)mask;
  if (((uint32_t)ip & m) != ((uint32_t)gw & m) || ip == gw) {
    server.send(400, "text/plain", "The IP address must be in the same network as the gateway (and not the gateway itself).");
    return;
  }
  cfg.staticIp = true;
  cfg.ip   = ip.toString();
  cfg.gw   = gw.toString();
  cfg.mask = mask.toString();
  cfg.dns  = dnsArg.length() ? dns.toString() : "";
  saveSettings();
  server.send(200, "text/plain", "Saved. Rebooting - open http://" + cfg.ip);
  restartAtMs = millis() + 1000;
}

void handleRebootApi() {
  if (!checkAuth()) return;
  server.send(200, "text/plain", "Rebooting...");
  restartAtMs = millis() + 1000;
}

// Scan uploaded bytes for "DMXRELAY_UNIT=<letter>;" (the tag can span chunks).
// The prefix has no repeated 'D', so restarting the match on a mismatch is enough.
void scanForUnitTag(const uint8_t* buf, size_t len) {
  for (size_t i = 0; i < len; i++) {
    char c = (char)buf[i];
    if (otaTagMatch < UNIT_TAG_PREFIX_LEN) {
      if (c == UNIT_TAG[otaTagMatch]) otaTagMatch++;
      else otaTagMatch = (c == UNIT_TAG[0]) ? 1 : 0;
    } else if (otaTagMatch == UNIT_TAG_PREFIX_LEN) {
      otaTagCandidate = c;
      otaTagMatch++;
    } else {
      if (c == ';' && (otaTagCandidate == 'F' || otaTagCandidate == 'L')) {
        if (otaFoundUnit && otaFoundUnit != otaTagCandidate) otaTagConflict = true;
        otaFoundUnit = otaTagCandidate;
      }
      otaTagMatch = (c == UNIT_TAG[0]) ? 1 : 0;
    }
  }
}

// Called after the upload finished
void handleUpdateDone() {
  if (!checkAuth()) return;
  bool ok = otaAuthorized && otaError.isEmpty() && !Update.hasError();
  String failMsg = String("Update FAILED") + (otaError.length() ? String(": ") + otaError : String(""))
                 + ". The current firmware is still running. <a href='/update'>Try again</a>";
  server.send(200, "text/html", ok
    ? String("<meta http-equiv='refresh' content='15;url=/'>Update OK - rebooting. This page reloads in 15 s.")
    : failMsg);
  if (ok) {
    restartAtMs = millis() + 1000;
  } else {
    otaActive = false;
    dmx_driver_enable(DMX_PORT);
  }
}

// Called for each chunk of the uploaded file
void handleUpdateUpload() {
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    otaAuthorized = server.authenticate("admin", cfg.adminPass.c_str());
    if (!otaAuthorized) return;
    Serial.printf("Firmware update: %s\n", up.filename.c_str());
    otaError = "";
    otaFoundUnit = 0; otaTagConflict = false; otaTagMatch = 0; otaTagCandidate = 0;
    otaActive = true;
    setRelay(false, millis());            // relay OFF for the whole update
    dmx_driver_disable(DMX_PORT);         // flash writes pause the cache
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) Update.printError(Serial);
  } else if (up.status == UPLOAD_FILE_WRITE && otaAuthorized) {
    scanForUnitTag(up.buf, up.currentSize);
    if (Update.write(up.buf, up.currentSize) != up.currentSize) Update.printError(Serial);
  } else if (up.status == UPLOAD_FILE_END && otaAuthorized) {
    // Only switch to the new firmware if it was built for this unit.
    char mine = UNIT_TAG[UNIT_TAG_PREFIX_LEN];
    if (otaTagConflict || otaFoundUnit != mine) {
      if (!otaFoundUnit)
        otaError = "this file isn't DMX relay firmware 2.2.0 or newer (no unit tag found)";
      else if (otaTagConflict)
        otaError = "this file carries tags for both units";
      else
        otaError = mine == 'F'
          ? "this firmware was built for the BLACK LIGHT unit; this is the FOG unit"
          : "this firmware was built for the FOG unit; this is the BLACK LIGHT unit";
      Update.abort();
      Serial.printf("Update refused: %s\n", otaError.c_str());
    } else if (Update.end(true)) {
      Serial.printf("Update complete: %u bytes\n", up.totalSize);
    } else {
      Update.printError(Serial);
    }
  } else if (up.status == UPLOAD_FILE_ABORTED && otaAuthorized) {
    Update.abort();
    otaActive = false;
    dmx_driver_enable(DMX_PORT);
    Serial.println("Update aborted");
  }
}

// ================= Setup =================
void setup() {
  // Relay OFF before anything else
  pinMode(PIN_RELAY, OUTPUT);
  digitalWrite(PIN_RELAY, RELAY_ACTIVE_LOW ? HIGH : LOW);

  pinMode(PIN_LED_POWER, OUTPUT);
  pinMode(PIN_LED_DMX, OUTPUT);
  pinMode(PIN_LED_OUTPUT, OUTPUT);
  pinMode(PIN_BOOT, INPUT_PULLUP);
  if (BUTTON_TYPE == BTN_PUSH)         pinMode(PIN_BUTTON, INPUT_PULLUP);
  if (BUTTON_TYPE == BTN_TOUCH_MODULE) pinMode(PIN_BUTTON, INPUT_PULLDOWN);

  Serial.begin(115200);
  loadSettings();
  Serial.printf("\nDMX relay %s (%s, %s) - name %s, channel %u\n", FW_VERSION,
                UNIT_TYPE == UNIT_FOG ? "fog" : "blacklight", UNIT_TAG,
                cfg.name.c_str(), cfg.dmxAddress);

  if (BUTTON_TYPE == BTN_TOUCH_PAD) {
    uint32_t sum = 0;
    for (int i = 0; i < 16; i++) { sum += touchRead(PIN_BUTTON); delay(10); }
    touchBaseline = sum / 16;
  }

  // DMX
  dmx_config_t config = DMX_CONFIG_DEFAULT;
  dmx_personality_t personalities[] = {{1, "Relay"}};
  dmx_driver_install(DMX_PORT, &config, personalities, 1);
  dmx_set_pin(DMX_PORT, PIN_DMX_TX, PIN_DMX_RX, PIN_DMX_EN);

  // Wi-Fi
  WiFi.persistent(false);
  WiFi.setSleep(false);
  if (cfg.ssid.length()) startStation();
  else                   startSetupAP();

  if (MDNS.begin(cfg.name.c_str())) MDNS.addService("http", "tcp", 80);

  // Web server
  server.on("/",             HTTP_GET,  handleRoot);
  server.on("/api/status",   HTTP_GET,  handleStatus);
  server.on("/api/press",    HTTP_POST, handlePressApi);
  server.on("/api/settings", HTTP_POST, handleSettingsApi);
  server.on("/api/wifi",     HTTP_POST, handleWifiApi);
  server.on("/api/network",  HTTP_POST, handleNetworkApi);
  server.on("/api/reboot",   HTTP_POST, handleRebootApi);
  server.on("/update",       HTTP_GET,  handleUpdatePage);
  server.on("/update",       HTTP_POST, handleUpdateDone, handleUpdateUpload);
  server.onNotFound([]() { server.send(404, "text/plain", "Not found"); });
  server.begin();
}

// ================= Loop =================
void loop() {
  server.handleClient();
  uint32_t now = millis();
  wifiLoop(now);

  if (restartAtMs && (int32_t)(now - restartAtMs) >= 0) {
    setRelay(false, now);
    delay(100);
    ESP.restart();
  }

  // ---- Receive DMX ----
  if (!otaActive) {
    dmx_packet_t packet;
    if (dmx_receive(DMX_PORT, &packet, pdMS_TO_TICKS(10))) {
      if (packet.err == DMX_OK && packet.sc == 0x00 && packet.size > cfg.dmxAddress) {
        dmx_read(DMX_PORT, dmxData, packet.size);
        level = dmxData[cfg.dmxAddress];      // index 0 is the start code
        lastGoodMs = millis();
        if (!hasSignal) Serial.println("DMX signal OK");
        hasSignal = true;
      }
    }
  }
  now = millis();

  // ---- Signal loss ----
  if (hasSignal && now - lastGoodMs > SIGNAL_LOSS_MS) {
    hasSignal = false;
    Serial.println("DMX signal LOST");
  }

  // ---- DMX request with hysteresis ----
  if (!hasSignal) {
    if (UNIT_TYPE == UNIT_FOG) dmxRequest = false;   // fog: off; light: hold
  }
  else if (level >= ON_THRESHOLD)  dmxRequest = true;
  else if (level <= OFF_THRESHOLD) dmxRequest = false;

  bool dmxChanged = (dmxRequest != prevDmxRequest);
  prevDmxRequest  = dmxRequest;

  // ---- Inputs ----
  bool panelPressed = btnPanel.pressed(readPanelButton(), now);
  if (panelPressed && cfg.buttonEnabled) handlePress("button", now);

  // BOOT: short press = same as the button, hold 10 s = factory reset
  bool bootRaw = digitalRead(PIN_BOOT) == LOW;
  if (bootRaw && !bootDown) { bootDown = true; bootDownMs = now; }
  if (!bootRaw && bootDown) {
    bootDown = false;
    uint32_t held = now - bootDownMs;
    if (held >= DEBOUNCE_MS && held < 1000) handlePress("BOOT button", now);
  }
  if (bootDown && now - bootDownMs >= 10000) factoryReset();

  if (webPressPending) { webPressPending = false; handlePress("web page", now); }

  // ---- Output logic ----
  bool want;
  if (UNIT_TYPE == UNIT_FOG) {
    if (shotActive && now - shotStartMs >= min(FOG_SHOT_MS, MAX_ON_MS)) {
      shotActive = false;
      Serial.println("Fog burst finished");
    }
    bool request = dmxRequest || shotActive;
    if (!request) lockedOut = false;               // re-arm once request drops
    want = request && !lockedOut;
    if (want && relayOn && now - onSinceMs >= MAX_ON_MS) {
      lockedOut  = true;
      shotActive = false;
      want       = false;
      Serial.println("Max on-time reached - locked out until DMX channel goes low");
    }
  } else {
    if (dmxChanged) lightState = dmxRequest;       // last action wins
    want = lightState;
  }
  if (otaActive) want = false;
  setRelay(want, now);

  // ---- LEDs ----
  bool pwr;
  if (wfState == WF_AP)              pwr = (now / 500) % 2;      // setup network
  else if (wfState == WF_CONNECTING) pwr = (now / 125) % 2;      // connecting
  else                               pwr = (now % 3000) >= 80;   // heartbeat
  digitalWrite(PIN_LED_POWER, pwr);
  digitalWrite(PIN_LED_DMX, hasSignal);
  digitalWrite(PIN_LED_OUTPUT, lockedOut ? ((now / 100) % 2) : relayOn);
}
