#pragma once
#include "cJSON.h"

// Home Assistant over MQTT. With a broker set, the miner shows up in Home
// Assistant by itself (MQTT discovery): hashrate, power, temperatures, fan,
// shares, best share, status, and switches for quiet hours and heater mode plus
// a restart button. State goes out every 10 s on axeforge/<hostname>/state.
namespace mqtt {
void start();
void reconfigure();  // settings changed: reconnect with the new broker
// {"on","connected","broker","error"} for the web UI
cJSON *json();
}
