// /api/announce: things for the device to say unprompted, from agents
// (nexus-pet, or the hub on their behalf). The Announcer
// (services/announce) decides when; see its README for the timing rules.
//
//   POST   /api/announce        {"text", "source"?, "level"?, "verbatim"?, "ask"?} -> 202 {"id", "status"}
//                               level: info (default), done, needs_answer, failed, urgent
//                               ask: {"risk"?: read (default), act, outward; "timeout_s"?: 300, max 600}
//                               makes it a yes-or-no question (level needs_answer)
//   GET    /api/announce/<id>   {"id", "status", "kind", "level", "source", "age_ms", "done_ms_ago"?}
//                               status: queued, delivering, spoken, chimed (not spoken:
//                               offline), skipped, cancelled. Answers at once: the server
//                               handles one request at a time, so callers poll (~1 s).
//                               A question also has "risk", "waiting" (spoken, no answer yet),
//                               "answer" (approved, denied, timeout, cancelled) and "by" (key, voice)
//   DELETE /api/announce/<id>   cancel while it is queued (409 once it is being delivered), or
//                               withdraw a question that waits for its answer
//   POST   /api/announce/<id>/answer  {"answer": "approve" | "deny"}: a spoken answer to the
//                               waiting question; 403 for risk outward (a key only), 409 if it
//                               isn't waiting
//
// Open on the LAN like the rest of the API: anyone on the Wi-Fi can make
// the board speak, but only a key press approves an outward question.

#include "Routes.h"
#include "http_server/HttpUtil.h"
#include "services/alarm/AlarmService.h"
#include "esp_timer.h"

#include <cstdlib>
#include <cstring>

using Services::AlarmService;

namespace {

constexpr size_t MAX_BODY = 2048;
constexpr size_t MAX_SOURCE = 32;
constexpr const char* PREFIX = "/api/announce/";

uint64_t nowMs() { return static_cast<uint64_t>(esp_timer_get_time() / 1000); }

// The id in /api/announce/<id>[suffix]; 0 if it isn't a number followed
// by the suffix (then the end or a query).
uint32_t idFromUri(httpd_req_t* req, const char* suffix = "") {
    const char* s = req->uri + strlen(PREFIX);
    char* end = nullptr;
    const unsigned long id = strtoul(s, &end, 10);
    if (end == s) return 0;
    const size_t n = strlen(suffix);
    if (strncmp(end, suffix, n) != 0) return 0;
    end += n;
    if (*end && *end != '?') return 0;
    return (uint32_t)id;
}

esp_err_t postHandler(httpd_req_t* req) {
    std::string body;
    if (!Http::readBody(req, body, MAX_BODY)) return Http::sendError(req, 400, "Missing or oversized body");
    JsonDocument doc;
    if (deserializeJson(doc, body) || !doc.is<JsonObject>()) return Http::sendError(req, 400, "Body must be a JSON object");
    JsonObject in = doc.as<JsonObject>();

    if (!in["text"].is<const char*>()) return Http::sendError(req, 400, "text (a string) is required");
    Announce::Request r;
    r.kind = Announce::Kind::Agent;
    r.text = in["text"].as<const char*>();
    if (r.text.empty()) return Http::sendError(req, 400, "text is empty");
    if (r.text.size() > Announce::Announcer::MAX_TEXT) return Http::sendError(req, 400, "text too long");
    if (!in["source"].isNull()) {
        if (!in["source"].is<const char*>()) return Http::sendError(req, 400, "source must be a string");
        r.source = in["source"].as<const char*>();
        if (r.source.size() > MAX_SOURCE) return Http::sendError(req, 400, "source too long");
    }
    if (!in["level"].isNull()) {
        const char* level = in["level"] | "";
        if (!Announce::parseLevel(level, r.level)) {
            return Http::sendError(req, 400, "level must be info, done, needs_answer, failed or urgent");
        }
    }
    r.verbatim = in["verbatim"] | false;
    if (!in["ask"].isNull()) {
        if (!in["ask"].is<JsonObject>()) return Http::sendError(req, 400, "ask must be an object");
        JsonObject ask = in["ask"].as<JsonObject>();
        r.ask = true;
        r.level = Announce::Level::NeedsAnswer;
        if (!ask["risk"].isNull() && !Announce::parseRisk(ask["risk"] | "", r.risk)) {
            return Http::sendError(req, 400, "ask.risk must be read, act or outward");
        }
        r.timeout_s = ask["timeout_s"] | 0u;
    }

    const uint32_t id = AlarmService::getInstance().announce(std::move(r));
    if (!id) return Http::sendError(req, 503, "Too many announcements waiting");
    JsonDocument out;
    out["id"] = id;
    out["status"] = "queued";
    return Http::sendJson(req, 202, out);
}

esp_err_t getHandler(httpd_req_t* req) {
    const uint32_t id = idFromUri(req);
    Announce::Item item;
    if (!id || !AlarmService::getInstance().announcer().find(id, item)) {
        return Http::sendError(req, 404, "No such announcement");
    }
    const uint64_t now = nowMs();
    JsonDocument out;
    out["id"] = item.id;
    out["status"] = Announce::statusName(item.status);
    out["kind"] = Announce::kindName(item.req.kind);
    out["level"] = Announce::levelName(item.req.level);
    out["source"] = item.req.source;
    out["age_ms"] = now - item.queued_ms;
    if (Announce::finished(item.status)) out["done_ms_ago"] = now - item.done_ms;
    if (item.req.ask) {
        out["risk"] = Announce::riskName(item.req.risk);
        out["waiting"] = Announce::waiting(item);
        if (item.answer != Announce::Answer::None) {
            out["answer"] = Announce::answerName(item.answer);
            if (item.by != Announce::By::None) out["by"] = Announce::byName(item.by);
        }
    }
    return Http::sendJson(req, 200, out);
}

esp_err_t answerHandler(httpd_req_t* req) {
    const uint32_t id = idFromUri(req, "/answer");
    if (!id) return Http::sendError(req, 404, "Use POST /api/announce/<id>/answer");
    std::string body;
    JsonDocument doc;
    if (!Http::readBody(req, body, 256) || deserializeJson(doc, body)) return Http::sendError(req, 400, "Invalid JSON body");
    const std::string answer = doc["answer"] | "";
    if (answer != "approve" && answer != "deny") return Http::sendError(req, 400, "answer must be approve or deny");
    switch (AlarmService::getInstance().announcer().answer(id, answer == "approve", Announce::By::Voice, nowMs())) {
    case Announce::AnswerResult::Answered: return Http::sendOk(req, "Answered");
    case Announce::AnswerResult::NeedsKey: return Http::sendError(req, 403, "Only a key press answers this question");
    default: return Http::sendError(req, 409, "That question isn't waiting for an answer");
    }
}

esp_err_t deleteHandler(httpd_req_t* req) {
    const uint32_t id = idFromUri(req);
    auto& announcer = AlarmService::getInstance().announcer();
    Announce::Item item;
    if (!id || !announcer.find(id, item)) return Http::sendError(req, 404, "No such announcement");
    // Reminders and the briefing belong to the schedule, not to this API.
    if (item.req.kind != Announce::Kind::Agent) return Http::sendError(req, 403, "Not an agent's announcement");
    // A waiting question can be withdrawn; anything else only while queued.
    if (!announcer.cancel(id, nowMs())) {
        return Http::sendError(req, 409, Announce::finished(item.status) ? "Already finished" : "Already being delivered");
    }
    return Http::sendOk(req, "Announcement cancelled");
}

} // namespace

namespace Routes {

void registerAnnounce(Http::Server& server) {
    server.on("/api/announce", HTTP_POST, postHandler);
    server.on("/api/announce/*", HTTP_GET, getHandler);
    server.on("/api/announce/*", HTTP_DELETE, deleteHandler);
    server.on("/api/announce/*", HTTP_POST, answerHandler);
}

} // namespace Routes
