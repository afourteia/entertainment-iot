#pragma once

void initDoorRelay();
void writeDoorRelay(bool on);
void connectEthernet();
void pollEthernet();
bool ethernetReady();
bool ethernetFailed();
void recordHttpTraffic();
void recoverEthernet(void (*failOff)());
