#include "bindings.h"
#include "services/announce/Announcer.h"
#include <nanobind/stl/optional.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/vector.h>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace Announce;

// Records what a delivery asked of the device, as strings the tests compare.
struct FakePort : Port {
    std::vector<std::string> events;
    bool open_ok = true;
    void chime() override { events.push_back("chime"); }
    bool openSession(bool quiet, uint32_t silence_ms) override {
        events.push_back(std::string("open:") + (quiet ? "quiet" : "chimes") + ":" + std::to_string(silence_ms) +
                         (open_ok ? "" : ":refused"));
        return open_ok;
    }
    void sendTurn(const std::string& prompt) override { events.push_back("turn:" + prompt); }
    void settled(const Item& i) override {
        events.push_back("settled:" + std::to_string(i.id) + ":" + statusName(i.status));
    }
};

struct Harness {
    explicit Harness(uint32_t first_id) : a(first_id) {}
    Announcer a;
    FakePort port;
};

Kind parseKind(const std::string& k) {
    if (k == "reminder") return Kind::Reminder;
    if (k == "action") return Kind::Action;
    if (k == "briefing") return Kind::Briefing;
    return Kind::Agent;
}

Session parseSession(const std::string& s) {
    if (s == "between") return Session::Between;
    if (s == "speaking") return Session::Speaking;
    if (s == "busy") return Session::Busy;
    return Session::Idle;
}

} // namespace

void init_announce(nb::module_& m) {
    nb::class_<Harness>(m, "Announcer")
        .def(nb::init<uint32_t>(), nb::arg("first_id") = 1)
        .def("submit",
             [](Harness& h, const std::string& kind, const std::string& text, const std::string& level,
                const std::string& source, bool verbatim, int ref, uint32_t followup_ms, uint64_t now) {
                 Request r;
                 r.kind = parseKind(kind);
                 if (!parseLevel(level, r.level)) throw nb::value_error("bad level");
                 r.text = text;
                 r.source = source;
                 r.verbatim = verbatim;
                 r.ref = ref;
                 r.followup_ms = followup_ms;
                 return h.a.submit(std::move(r), now);
             },
             nb::arg("kind"), nb::arg("text"), nb::arg("level") = "info", nb::arg("source") = "",
             nb::arg("verbatim") = false, nb::arg("ref") = 0, nb::arg("followup_ms") = 0, nb::arg("now") = 0)
        .def("status",
             [](Harness& h, uint32_t id) -> std::optional<std::string> {
                 Item i;
                 if (!h.a.find(id, i)) return std::nullopt;
                 return std::string(statusName(i.status));
             })
        .def("cancel", [](Harness& h, uint32_t id, uint64_t now) { return h.a.cancel(id, now); },
             nb::arg("id"), nb::arg("now") = 0)
        .def("live", [](Harness& h, uint32_t id) { return h.a.live(id); })
        .def("tick",
             [](Harness& h, uint64_t now, bool alarm, const std::string& session, bool online, uint32_t turns) {
                 Facts f;
                 f.now_ms = now;
                 f.alarm_active = alarm;
                 f.session = parseSession(session);
                 f.online = online;
                 f.turns_completed = turns;
                 return h.a.tick(f, h.port);
             },
             nb::arg("now"), nb::arg("alarm") = false, nb::arg("session") = "idle", nb::arg("online") = true,
             nb::arg("turns") = 0)
        .def("events",
             [](Harness& h) {
                 std::vector<std::string> e;
                 e.swap(h.port.events);
                 return e;
             })
        .def("set_open_ok", [](Harness& h, bool ok) { h.port.open_ok = ok; })
        .def("in_scheduled_turn", [](Harness& h, uint64_t now, uint32_t turns) { return h.a.inScheduledTurn(now, turns); })
        .def("scheduled_turn", [](Harness& h) { return h.a.scheduledTurn(); })
        .def("delivering", [](Harness& h) { return h.a.delivering(); })
        // Questions: ask(text, risk, timeout_s, source, now) -> id;
        // answer(id or 0, approve, by "key"/"voice", now) -> "answered", "no_question", "needs_key";
        // question(id) -> (answer, by) or None; waiting() -> id of the waiting question or 0.
        .def("ask",
             [](Harness& h, const std::string& text, const std::string& risk, uint32_t timeout_s,
                const std::string& source, uint64_t now) {
                 Request r;
                 r.kind = Kind::Agent;
                 r.level = Level::NeedsAnswer;
                 r.text = text;
                 r.source = source;
                 r.ask = true;
                 if (!parseRisk(risk, r.risk)) throw nb::value_error("bad risk");
                 r.timeout_s = timeout_s;
                 return h.a.submit(std::move(r), now);
             },
             nb::arg("text"), nb::arg("risk") = "read", nb::arg("timeout_s") = 0, nb::arg("source") = "Claude",
             nb::arg("now") = 0)
        .def("answer",
             [](Harness& h, uint32_t id, bool approve, const std::string& by, uint64_t now) {
                 switch (h.a.answer(id, approve, by == "voice" ? By::Voice : By::Key, now)) {
                 case AnswerResult::Answered: return std::string("answered");
                 case AnswerResult::NeedsKey: return std::string("needs_key");
                 default: return std::string("no_question");
                 }
             },
             nb::arg("id"), nb::arg("approve"), nb::arg("by") = "key", nb::arg("now") = 0)
        .def("question",
             [](Harness& h, uint32_t id) -> std::optional<std::vector<std::string>> {
                 Item i;
                 if (!h.a.find(id, i)) return std::nullopt;
                 return std::vector<std::string>{answerName(i.answer), byName(i.by)};
             })
        .def("waiting", [](Harness& h) -> uint32_t {
            Item i;
            return h.a.waitingQuestion(i) ? i.id : 0;
        });
    m.attr("ANNOUNCE_CHIME_MS") = Announcer::CHIME_MS;
    m.attr("ANNOUNCE_SPEAK_TIMEOUT_MS") = Announcer::SPEAK_TIMEOUT_MS;
    m.attr("ANNOUNCE_SCHEDULED_TURN_MS") = Announcer::SCHEDULED_TURN_MS;
    m.attr("ANNOUNCE_OFFLINE_GAP_MS") = Announcer::OFFLINE_CHIME_GAP_MS;
    m.attr("ANNOUNCE_MAX_QUEUED") = Announcer::MAX_QUEUED;
    m.attr("ANNOUNCE_MAX_TEXT") = Announcer::MAX_TEXT;
    m.attr("ANNOUNCE_ASK_DEFAULT_S") = Announcer::ASK_DEFAULT_S;
    m.attr("ANNOUNCE_ASK_MAX_S") = Announcer::ASK_MAX_S;
    m.attr("ANNOUNCE_HISTORY") = Announcer::HISTORY;
}
