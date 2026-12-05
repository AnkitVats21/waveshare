#pragma once

#include <string>

// Secrets kept in NVS, never in files on the SD card.
//   creds/gemini_api_key          Gemini API key
//   creds/mcp_token               MCP server bearer token
//   creds/hub_token               shared secret for the hub link (HubLink)
//   creds/relay_token             the relay hub's token (RelayLink)
//   wifi_store/ssid, /password    station credentials
// Values are never logged.
namespace credentials {

std::string geminiApiKey();  // empty if none is stored
bool hasGeminiApiKey();
bool setGeminiApiKey(const std::string& key);

std::string mcpToken();  // empty if none is stored
bool hasMcpToken();
bool setMcpToken(const std::string& token);  // "" erases it

std::string agentMcpToken();  // Pluto standalone: nexus-pet's MCP; empty if none
bool setAgentMcpToken(const std::string& token);  // "" erases it

std::string hubToken();  // empty if none is stored
bool setHubToken(const std::string& token);  // "" erases it

std::string relayToken();  // empty if none is stored
bool setRelayToken(const std::string& token);  // "" erases it

struct Wifi {
    std::string ssid;
    std::string password;
};
bool loadWifi(Wifi& out);  // false if no SSID is stored
bool saveWifi(const Wifi& wifi);
bool clearWifi();

// Moves secrets found on the SD card into NVS, then removes them from the card:
//   /sdcard/wifi_config.json    {"ssid","password"}: imported, file deleted
//   /sdcard/gemini_config.json  "api_key": imported, key removed from the file
//                               (model, voice and system_prompt stay)
//   /sdcard/settings.txt        wifi.* and mqtt.* lines dropped (unused)
// A value is removed from the card only after it reads back from NVS. Call
// after NVS is initialised and the SD card is mounted; this is also how a
// fresh device is provisioned (drop the JSON file on the card and boot).
void importFromSdCard();

}  // namespace credentials
