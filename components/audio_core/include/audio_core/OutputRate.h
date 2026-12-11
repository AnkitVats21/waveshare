#pragma once

#include <atomic>
#include <cstdint>

#include "core_sysdb/AudioRates.h"

// The rate the speaker codec runs at: LOCAL_SAMPLE_RATE (32 kHz), or
// SPEAKER_MODE_RATE in speaker mode. Any task may request a rate; the mixer
// task (SpeakerPlaybackTask) makes the switch between two writes, so no
// write is in flight while the I2S clock changes, and then reports it.
namespace OutputRate {

constexpr uint32_t SPEAKER_MODE_RATE = 48000;

inline std::atomic<uint32_t> g_requested{LOCAL_SAMPLE_RATE};
inline std::atomic<uint32_t> g_current{LOCAL_SAMPLE_RATE};

inline void request(uint32_t hz) { g_requested.store(hz); }
inline uint32_t requested() { return g_requested.load(); }
inline uint32_t current() { return g_current.load(); }
// Mixer only.
inline void setCurrent(uint32_t hz) { g_current.store(hz); }

} // namespace OutputRate
