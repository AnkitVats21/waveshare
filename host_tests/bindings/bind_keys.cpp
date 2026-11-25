#include "bindings.h"
#include "app/input/KeyGesture.h"
#include "app/input/PlayKey.h"
#include "app/input/KeyModes.h"
#include <nanobind/stl/string.h>
#include <string>

namespace {

std::string eventName(Input::KeyGesture::Event e) {
    switch (e) {
    case Input::KeyGesture::Event::Down: return "down";
    case Input::KeyGesture::Event::LongPress: return "long";
    case Input::KeyGesture::Event::Click: return "click";
    case Input::KeyGesture::Event::Hold: return "hold";
    default: return "";
    }
}

} // namespace

void init_keys(nb::module_& m) {
    using G = Input::KeyGesture;
    nb::class_<G>(m, "KeyGesture")
        .def(nb::init<>())
        .def("update", [](G& g, bool pressed, uint32_t now_ms) { return eventName(g.update(pressed, now_ms)); })
        .def("down", &G::down);
    m.attr("LONG_PRESS_MS") = G::LONG_PRESS_MS;
    m.attr("HOLD_MS") = G::HOLD_MS;

    // KeyModes with names: modes "normal", "approval", "alarm"; gestures
    // "click", "long", "hold"; actions as KeyModes::name.
    using K = Input::KeyModes;
    auto modeOf = [](const std::string& s) {
        return s == "approval" ? K::Mode::Approval : s == "alarm" ? K::Mode::Alarm : K::Mode::Normal;
    };
    auto gestureOf = [](const std::string& s) {
        return s == "long" ? K::Gesture::LongPress : s == "hold" ? K::Gesture::Hold
             : s == "down" ? K::Gesture::Down : K::Gesture::Click;
    };
    nb::class_<K>(m, "KeyModes")
        .def(nb::init<>())
        .def("set", [modeOf](K& k, const std::string& mode, bool on) { k.set(modeOf(mode), on); })
        .def("on", [modeOf](const K& k, const std::string& mode) { return k.on(modeOf(mode)); })
        .def("top", [](const K& k) { return std::string(K::name(k.top())); })
        .def("owner", [](const K& k, int key) { return std::string(K::name(k.owner(key))); })
        .def("down", [](K& k, int key) { return std::string(K::name(k.down(key))); })
        .def("gesture", [gestureOf](const K& k, int key, const std::string& g) {
            return std::string(K::name(k.gesture(key, gestureOf(g))));
        })
        .def("release", &K::release);

    // PlayKey with names for media ("none", "playing", "paused") and actions
    // ("", "toggle", "start", "end").
    using P = Input::PlayKey;
    auto actionName = [](P::Action a) -> std::string {
        switch (a) {
        case P::Action::TogglePlay: return "toggle";
        case P::Action::StartSession: return "start";
        case P::Action::EndSession: return "end";
        default: return "";
        }
    };
    nb::class_<P>(m, "PlayKey")
        .def(nb::init<>())
        .def("click", [actionName](P& p, bool session_open, const std::string& media, uint32_t now_ms) {
            const P::Media md = media == "playing" ? P::Media::Playing
                              : media == "paused"  ? P::Media::Paused : P::Media::None;
            return actionName(p.click(session_open, md, now_ms));
        })
        .def("tick", [actionName](P& p, uint32_t now_ms) { return actionName(p.tick(now_ms)); })
        .def("pending", &P::pending);
    m.attr("DOUBLE_CLICK_MS") = P::DOUBLE_CLICK_MS;
}
