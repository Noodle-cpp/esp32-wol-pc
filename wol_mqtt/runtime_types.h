#pragma once

#include <Arduino.h>

struct RtPc {
  char id[12];
  char title[40];
  uint8_t mac[6];
  char ip[16];
  char aliases[128];
};

struct RtConfig {
  char wifiSsid[33];
  char wifiPass[65];
  char wolBroadcast[16];
  char mqttHost[128];
  uint16_t mqttPort;
  char mqttUser[64];
  char mqttPass[64];
  char mqttClientId[40];
  char topicCmd[48];
  char topicStatus[48];
  char topicOnline[48];
  char hostname[32];
  bool mqttInsecure;
  RtPc pcs[2];
};
