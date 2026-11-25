#pragma once

#include "http_server/HttpServer.h"

#ifndef CONFIG_WAVESHARE_HTTP_FILE_SERVER_BASE_PATH
#define CONFIG_WAVESHARE_HTTP_FILE_SERVER_BASE_PATH "/sdcard"
#endif

/**
 * @brief REST route modules. Each registers its endpoints on the server;
 * HttpService calls them in order on every server start.
 */
namespace Routes {

void registerWeb(Http::Server& server);     // /setup, /recovery
void registerWifi(Http::Server& server);    // /api/wifi/*, captive-portal probes
void registerFiles(Http::Server& server);   // /api/storage/info, /api/files*
void registerAudio(Http::Server& server);   // /api/audio/*
void registerMusic(Http::Server& server);   // /api/music/*
void registerSystem(Http::Server& server);  // /api/system/*, /api/logs, /api/led/set
void registerConfig(Http::Server& server);  // /api/config/*
void registerOta(Http::Server& server);     // /api/ota*, /api/ota/frontend*
void registerAlarms(Http::Server& server);  // /api/alarms*
void registerAnnounce(Http::Server& server); // /api/announce*
void registerAlerts(Http::Server& server);  // /api/alerts*
void registerTime(Http::Server& server);    // /api/time*
void registerAssistant(Http::Server& server); // /api/assistant/*
void registerDb(Http::Server& server);        // /api/db/<name>
void registerRecordings(Http::Server& server); // /api/recordings*
void registerMcp(Http::Server& server);        // /api/mcp*
void registerHub(Http::Server& server);        // /api/hub
void registerFrontend(Http::Server& server); // GET /* catch-all: frontend bundle; register last

} // namespace Routes
