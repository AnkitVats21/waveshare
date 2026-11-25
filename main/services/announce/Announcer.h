#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace Announce {

/**
 * @brief The one owner of everything the device says unprompted: due
 * reminders and actions, the briefing after an alarm, and messages from
 * agents (`POST /api/announce`). Plain C++ with no ESP-IDF calls, host-tested
 * (test_announcer.py).
 *
 * Items wait in a queue; the alarm task calls tick() with the facts of the
 * moment, and the Announcer delivers what may go now through a Port:
 *
 *   QUEUED --> chime (unless only actions) --> open a session, or join the
 *   open one between turns --> send the first turn --> SPOKEN once Gemini
 *   speaks; no speech within SPEAK_TIMEOUT_MS (or no Wi-Fi) --> CHIMED
 *   (chimes OFFLINE_CHIMES times) or SKIPPED (actions, the briefing).
 *
 * Timing rules: nothing starts while an alarm rings or is snoozed, and an
 * alarm that starts during a delivery sends its items back to the queue.
 * Reminders, actions, the briefing and urgent messages join an open session
 * between turns; other agent messages wait until the session has ended.
 * Everything that may go together goes in one session.
 *
 * Thread-safe: submit/find/cancel from any task, tick from one.
 */

enum class Kind : uint8_t { Reminder, Action, Briefing, Agent };
enum class Level : uint8_t { Info, Done, NeedsAnswer, Failed, Urgent };
enum class Status : uint8_t {
    Queued,
    Delivering,
    Spoken,     // Gemini started speaking the turn that carried it
    Chimed,     // could not be spoken (offline): chimed instead
    Skipped,    // an action or the briefing that could not be carried out
    Cancelled,  // cancel() while it was queued
};

const char* kindName(Kind k);
const char* levelName(Level l);
const char* statusName(Status s);
// False if `name` is not a level.
bool parseLevel(const std::string& name, Level& out);
inline bool finished(Status s) { return s != Status::Queued && s != Status::Delivering; }

struct Request {
    Kind kind = Kind::Agent;
    Level level = Level::Info;
    std::string source;      // agent name ("Claude"); empty for the device's own
    std::string text;
    bool verbatim = false;   // say it word for word
    int ref = 0;             // the reminder's id in system.ndb (reminders, actions)
    uint32_t followup_ms = 0;  // session silence timeout; 0 = the default
};

struct Item {
    uint32_t id = 0;
    Request req;
    Status status = Status::Queued;
    uint64_t queued_ms = 0;
    uint64_t done_ms = 0;
};

// The session as the Announcer needs to know it.
enum class Session : uint8_t {
    Idle,      // no session
    Between,   // open and between turns (listening, or the follow-up window)
    Speaking,  // the assistant is speaking
    Busy,      // starting, connecting, closing, or backing off after an error
};

struct Facts {
    uint64_t now_ms = 0;
    bool alarm_active = false;   // ringing or snoozed
    Session session = Session::Idle;
    bool online = true;          // Wi-Fi up
    uint32_t turns_completed = 0;  // the voice agent's completed model turns
};

// What a delivery does on the device. Called from tick(), on the ticking task.
class Port {
public:
    virtual ~Port() = default;
    virtual void chime() = 0;
    // Opens a session; quiet = without the wake chimes. False if it can't now.
    virtual bool openSession(bool quiet, uint32_t silence_ms) = 0;
    virtual void sendTurn(const std::string& prompt) = 0;
    // An item reached its final status (called without the lock held).
    virtual void settled(const Item& item) = 0;
};

class Announcer {
public:
    static constexpr uint32_t CHIME_MS = 1000;            // the session opens after the chime
    static constexpr uint32_t SPEAK_TIMEOUT_MS = 25000;   // no speech this long after: offline
    static constexpr uint32_t SCHEDULED_TURN_MS = 60000;  // the delivery turn may run this long after
    static constexpr int OFFLINE_CHIMES = 3;
    static constexpr uint32_t OFFLINE_CHIME_GAP_MS = 2500;
    static constexpr size_t MAX_QUEUED = 16;
    static constexpr size_t MAX_TEXT = 600;
    static constexpr size_t HISTORY = 16;                 // finished items kept for find()
    static constexpr uint32_t RETRY_MS = 500;             // waiting for the device to be free

    explicit Announcer(uint32_t first_id = 1) : m_next_id(first_id ? first_id : 1) {}

    // Queues it; returns its id, 0 if the queue is full or the text is empty.
    uint32_t submit(Request req, uint64_t now_ms);
    // A copy of the item; false if unknown (or long finished).
    bool find(uint32_t id, Item& out) const;
    // Cancels a queued item. False if unknown or no longer queued.
    bool cancel(uint32_t id, uint64_t now_ms);
    // Queued or being delivered.
    bool live(uint32_t id) const;

    // Advances deliveries; returns ms until it needs the task again, 0 if idle.
    uint32_t tick(const Facts& f, Port& port);

    // True while Gemini answers a delivery: nobody asked for that turn.
    bool inScheduledTurn(uint64_t now_ms, uint32_t turns_completed) const;
    // turns_completed when the last delivery turn was sent.
    uint32_t scheduledTurn() const { return m_sched_turn.load(); }
    bool delivering() const;

    // The first turn of a delivery session (exposed for the tests).
    static std::string prompt(const std::vector<Request>& items);

private:
    enum class Phase : uint8_t { None, Chime, Speaking, Offline };

    Item* get(uint32_t id);
    const Item* get(uint32_t id) const;
    void start(const Facts& f, Port& port);
    void requeue();
    void send(const Facts& f, Port& port);
    void offline(const Facts& f);
    void settle(uint32_t id, Status s, uint64_t now_ms);
    void prune();
    uint32_t wait(const Facts& f) const;

    mutable std::mutex m_mutex;
    std::deque<Item> m_items;        // queued, delivering, then finished (oldest first)
    std::vector<uint32_t> m_batch;   // being delivered
    std::vector<Item> m_settled;     // to report to the port after unlocking
    Phase m_phase = Phase::None;
    bool m_quiet = false;            // the batch opens the session without chimes
    uint32_t m_silence_ms = 0;
    std::string m_prompt;
    uint64_t m_next_ms = 0;          // next step (Chime, Offline) or deadline (Speaking)
    uint64_t m_started_ms = 0;
    int m_chimes_left = 0;
    uint32_t m_next_id;
    // Read by other tasks (inScheduledTurn, from the tool handlers).
    std::atomic<uint32_t> m_sched_turn{0};
    std::atomic<uint64_t> m_sched_until_ms{0};
};

} // namespace Announce
