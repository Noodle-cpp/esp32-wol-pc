/*
  ESP32-S3 — Wake-on-LAN по MQTT (2 ПК) + mDNS + веб-настройки (NVS/SoftAP)

  MQTT topic home/pc/cmd: pc1 | pc2 | aliases
  HTTP:
    /              — статус + IP + hostname
    /status        — JSON
    /wol?pc=pc1|pc2
    /config        — настройки (Wi‑Fi, MQTT, ПК)
    /reboot
    /reset-config  — сброс NVS к дефолтам из config.h

  Первый запуск / нет Wi‑Fi: SoftAP ESP32-WoL-Setup → http://192.168.4.1/config
  В сети: http://esp32-wol.local/
*/

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WiFiUdp.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <NetBIOS.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <time.h>
#include "config.h"
#include "runtime_types.h"

enum Stage : uint8_t {
  STAGE_BOOT = 0,
  STAGE_WIFI_CONNECTING,
  STAGE_WIFI_OK,
  STAGE_WIFI_FAIL,
  STAGE_AP_MODE,
  STAGE_NTP_OK,
  STAGE_MQTT_CONNECTING,
  STAGE_MQTT_OK,
  STAGE_MQTT_FAIL,
  STAGE_CMD_RECEIVED,
  STAGE_WOL_SENDING,
  STAGE_WOL_SENT,
  STAGE_WOL_FAIL,
  STAGE_UNKNOWN_PC,
};

static const char *stageName(Stage s) {
  switch (s) {
    case STAGE_BOOT: return "boot";
    case STAGE_WIFI_CONNECTING: return "wifi_connecting";
    case STAGE_WIFI_OK: return "wifi_ok";
    case STAGE_WIFI_FAIL: return "wifi_fail";
    case STAGE_AP_MODE: return "ap_mode";
    case STAGE_NTP_OK: return "ntp_ok";
    case STAGE_MQTT_CONNECTING: return "mqtt_connecting";
    case STAGE_MQTT_OK: return "mqtt_ok";
    case STAGE_MQTT_FAIL: return "mqtt_fail";
    case STAGE_CMD_RECEIVED: return "cmd_received";
    case STAGE_WOL_SENDING: return "wol_sending";
    case STAGE_WOL_SENT: return "wol_sent";
    case STAGE_WOL_FAIL: return "wol_fail";
    case STAGE_UNKNOWN_PC: return "unknown_pc";
    default: return "unknown";
  }
}

WiFiClientSecure secureClient;
PubSubClient mqtt(secureClient);
WebServer http(HTTP_PORT);
WiFiUDP udp;
Preferences prefs;
RtConfig cfg;

Stage currentStage = STAGE_BOOT;
String lastDetail = "booting";
String lastTargetId = "";
unsigned long lastStatusMs = 0;
unsigned long lastMqttAttemptMs = 0;
unsigned long lastWifiAttemptMs = 0;
unsigned long wolCount = 0;
unsigned long cmdCount = 0;
bool httpStarted = false;
bool mdnsStarted = false;
bool discoveryReady = false;
bool apMode = false;
bool udpReady = false;
uint8_t wifiFailStreak = 0;
String lastCmdPayload = "";
String lastWolPcId = "";
unsigned long lastWolMs = 0;

void setStage(Stage s, const String &detail) {
  currentStage = s;
  lastDetail = detail;
  Serial.printf("[STAGE:%s] %s\n", stageName(s), detail.c_str());
}

String macToStr(const uint8_t *mac) {
  char buf[18];
  snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  return String(buf);
}

bool parseMac(const String &s, uint8_t out[6]) {
  unsigned int b[6];
  if (sscanf(s.c_str(), "%02x:%02x:%02x:%02x:%02x:%02x",
             &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6 &&
      sscanf(s.c_str(), "%02x-%02x-%02x-%02x-%02x-%02x",
             &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
    return false;
  }
  for (int i = 0; i < 6; i++) out[i] = (uint8_t)b[i];
  return true;
}

bool macIsEmpty(const uint8_t *mac) {
  for (int i = 0; i < 6; i++) {
    if (mac[i] != 0) return false;
  }
  return true;
}

void copyStr(char *dst, size_t n, const char *src) {
  if (!src) src = "";
  strncpy(dst, src, n - 1);
  dst[n - 1] = 0;
}

void loadDefaults() {
  copyStr(cfg.wifiSsid, sizeof(cfg.wifiSsid), WIFI_SSID);
  copyStr(cfg.wifiPass, sizeof(cfg.wifiPass), WIFI_PASSWORD);
  copyStr(cfg.wolBroadcast, sizeof(cfg.wolBroadcast), WOL_BROADCAST_IP);
  copyStr(cfg.mqttHost, sizeof(cfg.mqttHost), MQTT_HOST);
  cfg.mqttPort = MQTT_PORT;
  copyStr(cfg.mqttUser, sizeof(cfg.mqttUser), MQTT_USER);
  copyStr(cfg.mqttPass, sizeof(cfg.mqttPass), MQTT_PASSWORD);
  copyStr(cfg.mqttClientId, sizeof(cfg.mqttClientId), MQTT_CLIENT_ID);
  copyStr(cfg.topicCmd, sizeof(cfg.topicCmd), TOPIC_CMD);
  copyStr(cfg.topicStatus, sizeof(cfg.topicStatus), TOPIC_STATUS);
  copyStr(cfg.topicOnline, sizeof(cfg.topicOnline), TOPIC_ONLINE);
  copyStr(cfg.hostname, sizeof(cfg.hostname), DEVICE_HOSTNAME);
  cfg.mqttInsecure = MQTT_INSECURE;
  for (size_t i = 0; i < 2; i++) {
    copyStr(cfg.pcs[i].id, sizeof(cfg.pcs[i].id), PCS[i].id);
    copyStr(cfg.pcs[i].title, sizeof(cfg.pcs[i].title), PCS[i].title);
    memcpy(cfg.pcs[i].mac, PCS[i].mac, 6);
    copyStr(cfg.pcs[i].ip, sizeof(cfg.pcs[i].ip), PCS[i].ip);
    copyStr(cfg.pcs[i].aliases, sizeof(cfg.pcs[i].aliases), PCS[i].aliases);
  }
}

void saveConfig() {
  prefs.begin("wol", false);
  prefs.putString("wifi_ssid", cfg.wifiSsid);
  prefs.putString("wifi_pass", cfg.wifiPass);
  prefs.putString("wol_bcast", cfg.wolBroadcast);
  prefs.putString("mqtt_host", cfg.mqttHost);
  prefs.putUShort("mqtt_port", cfg.mqttPort);
  prefs.putString("mqtt_user", cfg.mqttUser);
  prefs.putString("mqtt_pass", cfg.mqttPass);
  prefs.putString("mqtt_cid", cfg.mqttClientId);
  prefs.putString("t_cmd", cfg.topicCmd);
  prefs.putString("t_status", cfg.topicStatus);
  prefs.putString("t_online", cfg.topicOnline);
  prefs.putString("hostname", cfg.hostname);
  prefs.putBool("mqtt_insec", cfg.mqttInsecure);
  for (int i = 0; i < 2; i++) {
    String p = "pc" + String(i) + "_";
    prefs.putString((p + "id").c_str(), cfg.pcs[i].id);
    prefs.putString((p + "title").c_str(), cfg.pcs[i].title);
    prefs.putString((p + "mac").c_str(), macToStr(cfg.pcs[i].mac));
    prefs.putString((p + "ip").c_str(), cfg.pcs[i].ip);
    prefs.putString((p + "alias").c_str(), cfg.pcs[i].aliases);
  }
  prefs.putBool("cfg_ok", true);
  prefs.end();
}

void loadConfig() {
  loadDefaults();
  prefs.begin("wol", true);
  bool ok = prefs.getBool("cfg_ok", false);
  if (!ok) {
    prefs.end();
    Serial.println(F("[CFG] NVS empty — using config.h defaults"));
    return;
  }

  String s;
  s = prefs.getString("wifi_ssid", cfg.wifiSsid);
  copyStr(cfg.wifiSsid, sizeof(cfg.wifiSsid), s.c_str());
  s = prefs.getString("wifi_pass", cfg.wifiPass);
  copyStr(cfg.wifiPass, sizeof(cfg.wifiPass), s.c_str());
  s = prefs.getString("wol_bcast", cfg.wolBroadcast);
  copyStr(cfg.wolBroadcast, sizeof(cfg.wolBroadcast), s.c_str());
  s = prefs.getString("mqtt_host", cfg.mqttHost);
  copyStr(cfg.mqttHost, sizeof(cfg.mqttHost), s.c_str());
  cfg.mqttPort = prefs.getUShort("mqtt_port", cfg.mqttPort);
  s = prefs.getString("mqtt_user", cfg.mqttUser);
  copyStr(cfg.mqttUser, sizeof(cfg.mqttUser), s.c_str());
  s = prefs.getString("mqtt_pass", cfg.mqttPass);
  copyStr(cfg.mqttPass, sizeof(cfg.mqttPass), s.c_str());
  s = prefs.getString("mqtt_cid", cfg.mqttClientId);
  copyStr(cfg.mqttClientId, sizeof(cfg.mqttClientId), s.c_str());
  s = prefs.getString("t_cmd", cfg.topicCmd);
  copyStr(cfg.topicCmd, sizeof(cfg.topicCmd), s.c_str());
  s = prefs.getString("t_status", cfg.topicStatus);
  copyStr(cfg.topicStatus, sizeof(cfg.topicStatus), s.c_str());
  s = prefs.getString("t_online", cfg.topicOnline);
  copyStr(cfg.topicOnline, sizeof(cfg.topicOnline), s.c_str());
  s = prefs.getString("hostname", cfg.hostname);
  copyStr(cfg.hostname, sizeof(cfg.hostname), s.c_str());
  cfg.mqttInsecure = prefs.getBool("mqtt_insec", cfg.mqttInsecure);

  for (int i = 0; i < 2; i++) {
    String p = "pc" + String(i) + "_";
    s = prefs.getString((p + "id").c_str(), cfg.pcs[i].id);
    copyStr(cfg.pcs[i].id, sizeof(cfg.pcs[i].id), s.c_str());
    s = prefs.getString((p + "title").c_str(), cfg.pcs[i].title);
    copyStr(cfg.pcs[i].title, sizeof(cfg.pcs[i].title), s.c_str());
    s = prefs.getString((p + "mac").c_str(), macToStr(cfg.pcs[i].mac));
    parseMac(s, cfg.pcs[i].mac);
    s = prefs.getString((p + "ip").c_str(), cfg.pcs[i].ip);
    copyStr(cfg.pcs[i].ip, sizeof(cfg.pcs[i].ip), s.c_str());
    s = prefs.getString((p + "alias").c_str(), cfg.pcs[i].aliases);
    copyStr(cfg.pcs[i].aliases, sizeof(cfg.pcs[i].aliases), s.c_str());
  }
  prefs.end();
  Serial.println(F("[CFG] loaded from NVS"));
}

void clearConfigNvs() {
  prefs.begin("wol", false);
  prefs.clear();
  prefs.end();
}

bool wifiConfigured() {
  if (!cfg.wifiSsid[0]) return false;
  if (String(cfg.wifiPass) == "YOUR_WIFI_PASSWORD") return false;
  if (String(cfg.wifiSsid) == "YOUR_WIFI_SSID") return false;
  return true;
}

String htmlEscape(const String &in) {
  String out;
  out.reserve(in.length() + 8);
  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else if (c == '"') out += "&quot;";
    else out += c;
  }
  return out;
}

String normalizeCmd(String s) {
  s.trim();
  s.toLowerCase();
  return s;
}

bool aliasMatch(const char *aliases, const String &cmd) {
  String list = aliases;
  list.toLowerCase();
  int start = 0;
  while (start <= list.length()) {
    int bar = list.indexOf('|', start);
    String token = (bar < 0) ? list.substring(start) : list.substring(start, bar);
    token.trim();
    if (token.length() && (cmd == token || cmd.indexOf(token) >= 0)) {
      if (token.length() <= 2) {
        if (cmd == token) return true;
      } else {
        return true;
      }
    }
    if (bar < 0) break;
    start = bar + 1;
  }
  return false;
}

const RtPc *findPc(const String &rawCmd) {
  String cmd = normalizeCmd(rawCmd);
  if (!cmd.length()) return nullptr;

  for (size_t i = 0; i < 2; i++) {
    if (cmd == String(cfg.pcs[i].id)) return &cfg.pcs[i];
  }

  const RtPc *best = nullptr;
  size_t bestLen = 0;
  for (size_t i = 0; i < 2; i++) {
    if (aliasMatch(cfg.pcs[i].aliases, cmd)) {
      size_t len = strlen(cfg.pcs[i].id);
      if (!best || len >= bestLen) {
        best = &cfg.pcs[i];
        bestLen = len;
      }
    }
  }

  String lower = cmd;
  if (lower.indexOf("втор") >= 0 || lower.indexOf("pc1") >= 0) {
    for (size_t i = 0; i < 2; i++) {
      if (String(cfg.pcs[i].id) == "pc1") return &cfg.pcs[i];
    }
  }

  return best;
}

String pcsListJson() {
  String out = "[";
  for (size_t i = 0; i < 2; i++) {
    if (i) out += ",";
    out += "{";
    out += "\"id\":\"";
    out += cfg.pcs[i].id;
    out += "\",\"title\":\"";
    out += cfg.pcs[i].title;
    out += "\",\"mac\":\"";
    out += macToStr(cfg.pcs[i].mac);
    out += "\",\"ip\":\"";
    out += cfg.pcs[i].ip;
    out += "\",\"ready\":";
    out += macIsEmpty(cfg.pcs[i].mac) ? "false" : "true";
    out += "}";
  }
  out += "]";
  return out;
}

String statusJson() {
  String ipSta = (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString() : "";
  String ipAp = apMode ? WiFi.softAPIP().toString() : "";
  String out = "{";
  out += "\"stage\":\"";
  out += stageName(currentStage);
  out += "\",\"detail\":\"";
  out += lastDetail;
  out += "\",\"hostname\":\"";
  out += cfg.hostname;
  out += "\",\"mdns\":\"";
  out += String(cfg.hostname) + ".local";
  out += "\",\"ap_mode\":";
  out += apMode ? "true" : "false";
  out += ",\"ip\":\"";
  out += ipSta;
  out += "\",\"ap_ip\":\"";
  out += ipAp;
  out += "\",\"last_target\":\"";
  out += lastTargetId;
  out += "\",\"wifi\":\"";
  out += (WiFi.status() == WL_CONNECTED) ? "up" : "down";
  out += "\",\"rssi\":";
  out += (WiFi.status() == WL_CONNECTED) ? String(WiFi.RSSI()) : "0";
  out += ",\"mqtt\":";
  out += mqtt.connected() ? "true" : "false";
  out += ",\"cmd_count\":";
  out += String(cmdCount);
  out += ",\"wol_count\":";
  out += String(wolCount);
  out += ",\"last_cmd\":\"";
  out += lastCmdPayload;
  out += "\",\"uptime_s\":";
  out += String(millis() / 1000UL);
  out += ",\"pcs\":";
  out += pcsListJson();
  out += "}";
  return out;
}

void publishStatus(bool force = false) {
  if (!mqtt.connected()) return;
  unsigned long now = millis();
  if (!force && (now - lastStatusMs) < 2000) return;
  lastStatusMs = now;
  String js = statusJson();
  mqtt.publish(cfg.topicStatus, js.c_str(), false);
}

struct WolCampaign {
  bool active;
  char id[12];
  uint8_t mac[6];
  IPAddress bcast;
  IPAddress direct;
  IPAddress bcastAll;
  uint8_t wave;
  uint8_t wavesTotal;
  uint16_t okTotal;
  unsigned long nextMs;
} wolCamp = {};

bool ensureUdp() {
  if (udpReady) return true;
  if (!udp.begin(0)) return false;
  udpReady = true;
  return true;
}

bool udpSendWolOnce(const uint8_t packet[102], IPAddress to, uint16_t port) {
  if (!udp.beginPacket(to, port)) return false;
  if (udp.write(packet, 102) != 102) {
    udp.endPacket();
    return false;
  }
  return udp.endPacket() == 1;
}

int sendWolBurst(const uint8_t mac[6], IPAddress bcast, IPAddress direct, IPAddress bcastAll) {
  uint8_t packet[102];
  memset(packet, 0xFF, 6);
  for (int i = 1; i <= 16; i++) memcpy(&packet[i * 6], mac, 6);

  const IPAddress targets[] = {bcast, bcastAll, direct};
  const uint16_t ports[] = {9, 7};
  int ok = 0;
  for (uint8_t t = 0; t < 3; t++) {
    for (uint8_t p = 0; p < 2; p++) {
      if (udpSendWolOnce(packet, targets[t], ports[p])) ok++;
    }
  }
  return ok;
}

void finishWolCampaign() {
  if (!wolCamp.active) return;
  bool ok = wolCamp.okTotal > 0;
  wolCamp.active = false;
  if (ok) {
    wolCount++;
    char detail[160];
    snprintf(detail, sizeof(detail),
             "%s waves=%u/%u ok_pkts=%u mac=%02X:%02X:%02X:%02X:%02X:%02X",
             wolCamp.id, wolCamp.wave, wolCamp.wavesTotal, wolCamp.okTotal,
             wolCamp.mac[0], wolCamp.mac[1], wolCamp.mac[2],
             wolCamp.mac[3], wolCamp.mac[4], wolCamp.mac[5]);
    setStage(STAGE_WOL_SENT, detail);
  } else {
    setStage(STAGE_WOL_FAIL, String(wolCamp.id) + ": udp send failed");
  }
  publishStatus(true);
}

void serviceWolCampaign() {
  if (!wolCamp.active) return;
  if (millis() < wolCamp.nextMs) return;
  if (WiFi.status() != WL_CONNECTED || !ensureUdp()) {
    wolCamp.nextMs = millis() + 200;
    return;
  }

  int ok = sendWolBurst(wolCamp.mac, wolCamp.bcast, wolCamp.direct, wolCamp.bcastAll);
  wolCamp.okTotal = (uint16_t)(wolCamp.okTotal + ok);
  wolCamp.wave++;
  Serial.printf("[WOL] wave %u/%u ok_pkts=%d total=%u id=%s\n",
                wolCamp.wave, wolCamp.wavesTotal, ok, wolCamp.okTotal, wolCamp.id);

  if (mqtt.connected()) mqtt.loop();

  if (wolCamp.wave >= wolCamp.wavesTotal) {
    finishWolCampaign();
    return;
  }
  static const uint16_t gaps[] = {200, 300, 500, 1000};
  uint8_t gi = wolCamp.wave - 1;
  if (gi >= 4) gi = 3;
  wolCamp.nextMs = millis() + gaps[gi];
}

bool sendWol(const RtPc *pc) {
  if (!pc) {
    setStage(STAGE_UNKNOWN_PC, "null target");
    publishStatus(true);
    return false;
  }

  if (wolCamp.active && String(wolCamp.id) == pc->id) {
    Serial.printf("[WOL] campaign already running for %s\n", pc->id);
    return true;
  }
  // Был 8с debounce — из‑за него повторный голос мог «молчать»; оставляем короткий
  if (!wolCamp.active && lastWolPcId == pc->id && (millis() - lastWolMs) < 2000UL) {
    Serial.printf("[WOL] debounce skip %s\n", pc->id);
    return true;
  }

  lastTargetId = pc->id;

  if (macIsEmpty(pc->mac)) {
    setStage(STAGE_WOL_FAIL, String(pc->id) + ": MAC not set");
    publishStatus(true);
    return false;
  }

  IPAddress bcast, direct, bcastAll;
  if (!bcast.fromString(cfg.wolBroadcast)) {
    setStage(STAGE_WOL_FAIL, "bad broadcast IP");
    publishStatus(true);
    return false;
  }
  if (!direct.fromString(pc->ip)) {
    setStage(STAGE_WOL_FAIL, String(pc->id) + ": bad IP");
    publishStatus(true);
    return false;
  }
  bcastAll = IPAddress(255, 255, 255, 255);

  WiFi.setSleep(false);
#if defined(WIFI_PS_NONE)
  WiFi.setSleep(WIFI_PS_NONE);
#endif
  if (!ensureUdp()) {
    setStage(STAGE_WOL_FAIL, "udp begin failed");
    publishStatus(true);
    return false;
  }

  setStage(STAGE_WOL_SENDING, String(pc->id) + " " + pc->title);

  wolCamp.active = false;  // на случай перезапуска кампании
  wolCamp.active = true;
  copyStr(wolCamp.id, sizeof(wolCamp.id), pc->id);
  memcpy(wolCamp.mac, pc->mac, 6);
  wolCamp.bcast = bcast;
  wolCamp.direct = direct;
  wolCamp.bcastAll = bcastAll;
  wolCamp.wave = 0;
  wolCamp.wavesTotal = 5;
  wolCamp.okTotal = 0;
  wolCamp.nextMs = 0;
  lastWolPcId = pc->id;
  lastWolMs = millis();

  serviceWolCampaign();
  return true;
}

void handleCommand(const String &msg) {
  cmdCount++;
  lastCmdPayload = msg;
  setStage(STAGE_CMD_RECEIVED, msg);

  const RtPc *pc = findPc(msg);
  if (!pc) {
    setStage(STAGE_UNKNOWN_PC, String("no match: ") + msg);
    publishStatus(true);
    return;
  }

  // Быстрый ack для Cloudflare Worker (до длинной WoL-кампании)
  if (mqtt.connected()) {
    mqtt.publish("home/pc/ack", pc->id, false);
  }
  publishStatus(true);
  sendWol(pc);
}

void onMqttMessage(char *topic, byte *payload, unsigned int length) {
  String msg;
  msg.reserve(length + 1);
  for (unsigned int i = 0; i < length; i++) msg += (char)payload[i];

  Serial.printf("[STAGE:MQTT_MSG] topic=%s payload=%s\n", topic, msg.c_str());
  if (String(topic) != cfg.topicCmd) return;
  handleCommand(msg);
}

void startSoftAP() {
  if (apMode) return;
  WiFi.mode(WIFI_AP_STA);
  bool ok;
  if (AP_PASSWORD && AP_PASSWORD[0]) {
    ok = WiFi.softAP(AP_SSID, AP_PASSWORD);
  } else {
    ok = WiFi.softAP(AP_SSID);
  }
  apMode = ok;
  if (ok) {
    setStage(STAGE_AP_MODE, String("SSID=") + AP_SSID + " IP=" + WiFi.softAPIP().toString());
    Serial.printf("[AP] Connect to '%s', open http://%s/config\n",
                  AP_SSID, WiFi.softAPIP().toString().c_str());
  } else {
    Serial.println(F("[AP] softAP failed"));
  }
}

void stopDiscovery() {
  if (mdnsStarted) {
    MDNS.end();
    mdnsStarted = false;
  }
  discoveryReady = false;
}

void setupDiscovery() {
  if (discoveryReady || WiFi.status() != WL_CONNECTED) return;
  discoveryReady = true;

  WiFi.setHostname(cfg.hostname);

  bool mdnsOk = MDNS.begin(cfg.hostname);
  if (mdnsOk) {
    MDNS.addService("http", "tcp", HTTP_PORT);
    MDNS.addServiceTxt("http", "tcp", "path", "/");
    mdnsStarted = true;
  } else {
    Serial.println(F("[mDNS] begin failed — используйте IP из Serial / HiveMQ home/pc/esp/ip"));
  }

  // На Windows чаще отвечает имя без .local (NetBIOS)
  NBNS.begin(cfg.hostname);

  String ip = WiFi.localIP().toString();
  Serial.println(F("======== HTTP ========"));
  Serial.printf("IP:            http://%s/\n", ip.c_str());
  Serial.printf("NetBIOS:       http://%s/\n", cfg.hostname);
  Serial.printf("mDNS:          http://%s.local/  (на Windows часто нужен Bonjour)\n", cfg.hostname);
  Serial.println(F("======================"));
}

void ensureWifi() {
  if (WiFi.status() == WL_CONNECTED) {
    wifiFailStreak = 0;
    return;
  }

  if (!wifiConfigured()) {
    startSoftAP();
    return;
  }

  unsigned long now = millis();
  if (now - lastWifiAttemptMs < 15000 && lastWifiAttemptMs != 0) {
    return;
  }
  lastWifiAttemptMs = now;

  setStage(STAGE_WIFI_CONNECTING, cfg.wifiSsid);
  Serial.printf("[WIFI] Connecting to '%s' ...\n", cfg.wifiSsid);

  WiFi.persistent(false);
  if (!apMode) {
    WiFi.mode(WIFI_STA);
  } else {
    WiFi.mode(WIFI_AP_STA);
  }
  WiFi.setSleep(false);
#if defined(WIFI_PS_NONE)
  WiFi.setSleep(WIFI_PS_NONE);
#endif
  WiFi.setHostname(cfg.hostname);
  if (!apMode) {
    WiFi.disconnect(false, false);
    delay(100);
  }
  WiFi.begin(cfg.wifiSsid, cfg.wifiPass);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    delay(400);
    Serial.print('.');
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    wifiFailStreak = 0;
    setStage(STAGE_WIFI_OK, WiFi.localIP().toString());
    if (apMode) {
      WiFi.softAPdisconnect(true);
      apMode = false;
      WiFi.mode(WIFI_STA);
    }
  } else {
    wifiFailStreak++;
    setStage(STAGE_WIFI_FAIL, String("status=") + String(WiFi.status()) +
                                  " fails=" + String(wifiFailStreak));
    if (wifiFailStreak >= 3) {
      startSoftAP();
    }
  }
}

void ensureNtp() {
  configTime(3 * 3600, 0, "pool.ntp.org", "time.nist.gov");
  struct tm ti;
  if (getLocalTime(&ti, 10000)) {
    setStage(STAGE_NTP_OK, "time synced");
  } else {
    Serial.println("[STAGE:NTP] sync failed");
  }
}

bool connectMqtt() {
  if (WiFi.status() != WL_CONNECTED) return false;
  if (mqtt.connected()) return true;

  unsigned long now = millis();
  if (now - lastMqttAttemptMs < 2000) return false;
  lastMqttAttemptMs = now;

  setStage(STAGE_MQTT_CONNECTING, cfg.mqttHost);

  // Чистый сокет перед reconnect — иначе TLS часто «залипает» в offline
  mqtt.disconnect();
  secureClient.stop();
  delay(30);

  if (cfg.mqttInsecure) {
    secureClient.setInsecure();
  }

  mqtt.setServer(cfg.mqttHost, cfg.mqttPort);
  mqtt.setCallback(onMqttMessage);
  mqtt.setBufferSize(4096);
  mqtt.setKeepAlive(30);

  // Уникальный id — два одинаковых clientId на брокере выбивают друг друга в offline
  String clientId = String(cfg.mqttClientId);
  clientId += "-";
  clientId += String((uint32_t)(ESP.getEfuseMac() & 0xFFFFFF), HEX);

  bool ok = mqtt.connect(
      clientId.c_str(),
      cfg.mqttUser,
      cfg.mqttPass,
      cfg.topicOnline,
      1,
      true,
      "offline");

  if (!ok) {
    char detail[64];
    snprintf(detail, sizeof(detail), "state=%d", mqtt.state());
    setStage(STAGE_MQTT_FAIL, detail);
    return false;
  }

  mqtt.publish(cfg.topicOnline, "online", true);
  mqtt.publish("home/pc/esp/ip", WiFi.localIP().toString().c_str(), true);
  mqtt.subscribe(cfg.topicCmd, 1);
  setStage(STAGE_MQTT_OK, String("sub ") + cfg.topicCmd + " as " + clientId);
  // Тяжёлый status чуть позже — не в тот же момент, что CONNECT
  lastStatusMs = 0;
  return true;
}

void handleRoot() {
  String ipSta = (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString() : "—";
  String ipAp = apMode ? WiFi.softAPIP().toString() : "—";
  String html = F("<!DOCTYPE html><html><head><meta charset=utf-8>"
                  "<meta name=viewport content=\"width=device-width,initial-scale=1\">"
                  "<title>ESP32 WoL</title>"
                  "<style>"
                  "body{font-family:system-ui,sans-serif;max-width:760px;margin:24px auto;padding:0 12px;line-height:1.45}"
                  "code,pre{background:#f4f4f4;padding:8px;border-radius:6px;display:block;white-space:pre-wrap}"
                  ".meta{background:#eef3ff;padding:12px 14px;border-radius:8px;margin:12px 0}"
                  "a.button{display:inline-block;margin:8px 8px 0 0;padding:10px 14px;background:#0b57d0;color:#fff;"
                  "text-decoration:none;border-radius:8px}"
                  "a.secondary{background:#5f6368}"
                  "</style></head><body>");
  html += F("<h1>ESP32 Wake-on-LAN</h1><div class=meta>");
  html += "<b>Hostname:</b> ";
  html += htmlEscape(cfg.hostname);
  html += "<br><b>IP (откройте так):</b> http://";
  html += htmlEscape(ipSta);
  html += "/<br><b>NetBIOS:</b> http://";
  html += htmlEscape(cfg.hostname);
  html += "/<br><b>mDNS:</b> http://";
  html += htmlEscape(cfg.hostname);
  html += ".local/ <span style=color:#666>(на Windows часто не работает без Bonjour)</span>";
  html += "<br><b>IP (AP):</b> ";
  html += htmlEscape(ipAp);
  html += "<br><b>MQTT:</b> ";
  html += mqtt.connected() ? "online" : "offline";
  html += F("</div><pre>");
  html += statusJson();
  html += F("</pre>");
  for (size_t i = 0; i < 2; i++) {
    html += "<a class=button href=\"/wol?pc=";
    html += cfg.pcs[i].id;
    html += "\">WoL ";
    html += htmlEscape(cfg.pcs[i].title);
    html += " (";
    html += cfg.pcs[i].id;
    html += ")</a>";
  }
  html += F("<a class=\"button secondary\" href=\"/status\">JSON</a>"
            "<a class=\"button secondary\" href=\"/config\">Настройки</a>"
            "</body></html>");
  http.send(200, "text/html; charset=utf-8", html);
}

void handleStatus() {
  http.send(200, "application/json", statusJson());
}

void handleWolHttp() {
  String pcId = http.hasArg("pc") ? http.arg("pc") : "pc2";
  const RtPc *pc = findPc(pcId);
  bool ok = sendWol(pc);
  http.send(ok ? 200 : 500, "application/json", statusJson());
}

void handleConfigGet() {
  String html = F("<!DOCTYPE html><html><head><meta charset=utf-8>"
                  "<meta name=viewport content=\"width=device-width,initial-scale=1\">"
                  "<title>Настройки ESP32 WoL</title>"
                  "<style>"
                  "body{font-family:system-ui,sans-serif;max-width:760px;margin:24px auto;padding:0 12px}"
                  "label{display:block;margin-top:12px;font-weight:600}"
                  "input,textarea{width:100%;box-sizing:border-box;padding:8px;margin-top:4px}"
                  "fieldset{border:1px solid #ddd;border-radius:8px;margin:16px 0;padding:12px}"
                  "legend{padding:0 6px}"
                  "button,.btn{display:inline-block;margin:8px 8px 0 0;padding:10px 14px;background:#0b57d0;"
                  "color:#fff;border:0;border-radius:8px;text-decoration:none;cursor:pointer}"
                  ".danger{background:#b3261e}"
                  ".hint{color:#555;font-size:0.92em}"
                  "</style></head><body>");
  html += F("<h1>Настройки</h1>"
            "<p class=hint>Сохраняется в NVS на плате. Те же MQTT host/user/pass нужны и в Cloudflare Worker "
            "(скрипт tools/set-worker-secrets.ps1).</p>"
            "<p><a href=\"/\">← Назад</a></p>"
            "<form method=POST action=\"/config\">");

  html += F("<fieldset><legend>Wi‑Fi</legend>");
  html += "<label>SSID</label><input name=wifi_ssid value=\"";
  html += htmlEscape(cfg.wifiSsid);
  html += "\"><label>Пароль</label><input name=wifi_pass type=password value=\"";
  html += htmlEscape(cfg.wifiPass);
  html += "\"><label>Hostname (mDNS)</label><input name=hostname value=\"";
  html += htmlEscape(cfg.hostname);
  html += "\"><label>WoL broadcast</label><input name=wol_bcast value=\"";
  html += htmlEscape(cfg.wolBroadcast);
  html += F("\"></fieldset>");

  html += F("<fieldset><legend>MQTT (ESP)</legend>");
  html += "<label>Host</label><input name=mqtt_host value=\"";
  html += htmlEscape(cfg.mqttHost);
  html += "\"><label>Port</label><input name=mqtt_port value=\"";
  html += String(cfg.mqttPort);
  html += "\"><label>User</label><input name=mqtt_user value=\"";
  html += htmlEscape(cfg.mqttUser);
  html += "\"><label>Password</label><input name=mqtt_pass type=password value=\"";
  html += htmlEscape(cfg.mqttPass);
  html += "\"><label>Client ID</label><input name=mqtt_cid value=\"";
  html += htmlEscape(cfg.mqttClientId);
  html += "\"><label>Topic cmd</label><input name=t_cmd value=\"";
  html += htmlEscape(cfg.topicCmd);
  html += "\"><label>Topic status</label><input name=t_status value=\"";
  html += htmlEscape(cfg.topicStatus);
  html += "\"><label>Topic online</label><input name=t_online value=\"";
  html += htmlEscape(cfg.topicOnline);
  html += "\"><label><input type=checkbox name=mqtt_insec value=1";
  if (cfg.mqttInsecure) html += " checked";
  html += F("> MQTT insecure (без проверки CA)</label></fieldset>");

  for (int i = 0; i < 2; i++) {
    html += "<fieldset><legend>ПК ";
    html += String(i + 1);
    html += " (";
    html += cfg.pcs[i].id;
    html += ")</legend>";
    html += "<label>ID</label><input name=pc";
    html += String(i);
    html += "_id value=\"";
    html += htmlEscape(cfg.pcs[i].id);
    html += "\"><label>Title</label><input name=pc";
    html += String(i);
    html += "_title value=\"";
    html += htmlEscape(cfg.pcs[i].title);
    html += "\"><label>MAC</label><input name=pc";
    html += String(i);
    html += "_mac value=\"";
    html += htmlEscape(macToStr(cfg.pcs[i].mac));
    html += "\"><label>IP</label><input name=pc";
    html += String(i);
    html += "_ip value=\"";
    html += htmlEscape(cfg.pcs[i].ip);
    html += "\"><label>Aliases (|)</label><input name=pc";
    html += String(i);
    html += "_alias value=\"";
    html += htmlEscape(cfg.pcs[i].aliases);
    html += "\"></fieldset>";
  }

  html += F("<button type=submit>Сохранить и перезагрузить</button></form>"
            "<p><a class=\"btn danger\" href=\"/reset-config\" "
            "onclick=\"return confirm('Сбросить NVS к config.h?')\">Сброс NVS</a> "
            "<a class=btn href=\"/reboot\">Перезагрузка</a></p>"
            "</body></html>");
  http.send(200, "text/html; charset=utf-8", html);
}

void applyConfigFromArgs() {
  auto setIf = [](const char *name, char *dst, size_t n) {
    if (http.hasArg(name)) copyStr(dst, n, http.arg(name).c_str());
  };

  setIf("wifi_ssid", cfg.wifiSsid, sizeof(cfg.wifiSsid));
  setIf("wifi_pass", cfg.wifiPass, sizeof(cfg.wifiPass));
  setIf("hostname", cfg.hostname, sizeof(cfg.hostname));
  setIf("wol_bcast", cfg.wolBroadcast, sizeof(cfg.wolBroadcast));
  setIf("mqtt_host", cfg.mqttHost, sizeof(cfg.mqttHost));
  if (http.hasArg("mqtt_port")) cfg.mqttPort = (uint16_t)http.arg("mqtt_port").toInt();
  setIf("mqtt_user", cfg.mqttUser, sizeof(cfg.mqttUser));
  setIf("mqtt_pass", cfg.mqttPass, sizeof(cfg.mqttPass));
  setIf("mqtt_cid", cfg.mqttClientId, sizeof(cfg.mqttClientId));
  setIf("t_cmd", cfg.topicCmd, sizeof(cfg.topicCmd));
  setIf("t_status", cfg.topicStatus, sizeof(cfg.topicStatus));
  setIf("t_online", cfg.topicOnline, sizeof(cfg.topicOnline));
  cfg.mqttInsecure = http.hasArg("mqtt_insec");

  for (int i = 0; i < 2; i++) {
    String p = "pc" + String(i) + "_";
    if (http.hasArg(p + "id")) copyStr(cfg.pcs[i].id, sizeof(cfg.pcs[i].id), http.arg(p + "id").c_str());
    if (http.hasArg(p + "title")) copyStr(cfg.pcs[i].title, sizeof(cfg.pcs[i].title), http.arg(p + "title").c_str());
    if (http.hasArg(p + "ip")) copyStr(cfg.pcs[i].ip, sizeof(cfg.pcs[i].ip), http.arg(p + "ip").c_str());
    if (http.hasArg(p + "alias")) copyStr(cfg.pcs[i].aliases, sizeof(cfg.pcs[i].aliases), http.arg(p + "alias").c_str());
    if (http.hasArg(p + "mac")) parseMac(http.arg(p + "mac"), cfg.pcs[i].mac);
  }
}

void handleConfigPost() {
  applyConfigFromArgs();
  saveConfig();
  http.send(200, "text/html; charset=utf-8",
            F("<!DOCTYPE html><html><meta charset=utf-8><body>"
              "<p>Сохранено. Перезагрузка…</p>"
              "<script>setTimeout(()=>location.href='/',2500)</script>"
              "</body></html>"));
  delay(500);
  ESP.restart();
}

void handleReboot() {
  http.send(200, "text/plain", "rebooting");
  delay(300);
  ESP.restart();
}

void handleResetConfig() {
  clearConfigNvs();
  http.send(200, "text/html; charset=utf-8",
            F("<!DOCTYPE html><html><meta charset=utf-8><body>"
              "<p>NVS очищен. Перезагрузка…</p></body></html>"));
  delay(400);
  ESP.restart();
}

void setupHttp() {
  if (httpStarted) return;
  http.on("/", handleRoot);
  http.on("/status", handleStatus);
  http.on("/wol", handleWolHttp);
  http.on("/config", HTTP_GET, handleConfigGet);
  http.on("/config", HTTP_POST, handleConfigPost);
  http.on("/reboot", handleReboot);
  http.on("/reset-config", handleResetConfig);
  http.begin();
  httpStarted = true;
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("[HTTP] http://%s/  |  http://%s/  |  http://%s.local/\n",
                  WiFi.localIP().toString().c_str(), cfg.hostname, cfg.hostname);
  }
  if (apMode) {
    Serial.printf("[HTTP] AP http://%s/config\n", WiFi.softAPIP().toString().c_str());
  }
}

void setup() {
  Serial.begin(115200);
  delay(2000);
  for (int i = 0; i < 5; i++) Serial.println();
  Serial.println(F("=== ESP32-S3 WoL MQTT (multi-PC + config UI) ==="));
  setStage(STAGE_BOOT, "start");

  loadConfig();
  WiFi.setHostname(cfg.hostname);

  if (!wifiConfigured()) {
    Serial.println(F("[BOOT] Wi-Fi not configured — SoftAP setup"));
    startSoftAP();
    setupHttp();
    return;
  }

  ensureWifi();
  if (WiFi.status() == WL_CONNECTED) {
    ensureNtp();
    setupDiscovery();
    setupHttp();
    connectMqtt();
  } else {
    setupHttp();
    Serial.println(F("[BOOT] WiFi not connected yet — will retry in loop()"));
  }
}

void loop() {
  if (apMode || httpStarted) {
    http.handleClient();
  }

  serviceWolCampaign();

  if (!wifiConfigured()) {
    delay(10);
    return;
  }

  if (WiFi.status() != WL_CONNECTED) {
    stopDiscovery();
    if (mqtt.connected()) mqtt.disconnect();
    ensureWifi();
    if (WiFi.status() == WL_CONNECTED) {
      ensureNtp();
      setupDiscovery();
      if (!httpStarted) setupHttp();
    } else if (apMode && !httpStarted) {
      setupHttp();
    }
  }

  if (WiFi.status() == WL_CONNECTED) {
    if (!discoveryReady) setupDiscovery();
    if (!httpStarted) setupHttp();
    if (!mqtt.connected()) {
      connectMqtt();
    } else {
      mqtt.loop();
      static unsigned long lastHb = 0;
      if (millis() - lastHb > 30000) {
        lastHb = millis();
        publishStatus(true);
        mqtt.publish("home/pc/esp/ip", WiFi.localIP().toString().c_str(), true);
      }
    }
  }

  delay(10);
}
