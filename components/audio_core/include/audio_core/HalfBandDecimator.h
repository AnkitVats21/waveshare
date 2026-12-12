#pragma once

#include <cstddef>
#include <cstdint>

// Halves the sample rate of interleaved int16 PCM (32 kHz -> 16 kHz for the
// wake-word AFE), low-pass filtering first so nothing above the new Nyquist
// folds back into the band.
//
// Dropping every other sample (what LinearResampler does at exactly 2:1)
// folds 8-16 kHz down into 0-8 kHz on the mics and on the AEC reference.
// The folded echo in the mics is not a linear filter of the folded
// reference, so echo cancellation can't remove it.
//
// The filter is a 71-tap Kaiser-windowed half-band FIR (beta 6.8): flat to
// within 0.003 dB up to 7 kHz, -6 dB at 8 kHz, at least 68 dB down from
// 9 kHz up. Half its taps are zero, so each output sample costs 19
// multiplies per channel. Every channel gets the same delay (35 input
// samples, about 1.1 ms), so the mics stay aligned with the reference.
//
// It keeps the last samples of each channel between calls, so a stream fed
// in chunks comes out the same as if fed whole. Not thread-safe: one stream
// per instance.
class HalfBandDecimator {
public:
  static constexpr int kTaps = 71;
  static constexpr int kMaxChannels = 4;

  HalfBandDecimator() { reset(); }

  // Clears the history and the input phase (start of a new stream).
  void reset();

  // Reads srcFrames frames of `channels` interleaved samples and writes one
  // output frame for every second input frame into dst. Returns the frames
  // written: srcFrames / 2, plus one when the phase left by an odd chunk
  // allows it. Channels above kMaxChannels: writes nothing, returns 0.
  size_t process(const int16_t* src, size_t srcFrames, int16_t* dst, int channels);

private:
  // Each channel's history twice over (a ring with a mirrored copy), so the
  // last kTaps samples are always contiguous at m_hist[ch][m_pos].
  float m_hist[kMaxChannels][2 * kTaps];
  int m_pos;           // where the oldest of the last kTaps samples sits
  bool m_odd;          // an input frame is pending its pair
};
