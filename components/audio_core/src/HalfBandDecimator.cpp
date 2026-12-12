#include "audio_core/HalfBandDecimator.h"

#include <cstring>

namespace {

// The non-zero taps either side of the centre (0.5), at odd offsets 1, 3,
// ..., 35. Kaiser-windowed sinc, beta 6.8, scaled so the taps sum to 1
// (unity gain at DC).
constexpr float kCoeffs[] = {
    3.1750862604e-01f,  -1.0368474100e-01f, 5.9696186850e-02f,  -4.0062115612e-02f,
    2.8647191233e-02f,  -2.1068747919e-02f, 1.5650222043e-02f,  -1.1611461458e-02f,
    8.5365544518e-03f,  -6.1782066191e-03f, 4.3745754652e-03f,  -3.0102936983e-03f,
    1.9970283596e-03f,  -1.2634566538e-03f, 7.5005489921e-04f,  -4.0641898386e-04f,
    1.8990343717e-04f,  -6.4900841588e-05f,
};
constexpr int kCentre = (HalfBandDecimator::kTaps - 1) / 2;  // 35
static_assert(sizeof(kCoeffs) / sizeof(kCoeffs[0]) == (kCentre + 1) / 2,
              "one coefficient per odd offset up to the centre");

// Round half away from zero and clamp. Not std::nearbyint: that is a
// library call per sample on the ESP32-S3 and cost ~15% of a core here.
inline int16_t saturate(float v) {
  if (v >= 32767.0f) return 32767;
  if (v <= -32768.0f) return -32768;
  return static_cast<int16_t>(v >= 0.0f ? v + 0.5f : v - 0.5f);
}

}  // namespace

void HalfBandDecimator::reset() {
  std::memset(m_hist, 0, sizeof(m_hist));
  m_pos = 0;
  m_odd = false;
}

size_t HalfBandDecimator::process(const int16_t* src, size_t srcFrames, int16_t* dst,
                                  int channels) {
  if (channels <= 0 || channels > kMaxChannels) return 0;
  size_t out = 0;
  for (size_t f = 0; f < srcFrames; ++f) {
    // Push the frame: overwrite the oldest sample in both copies, then the
    // window (oldest first) starts one further on.
    for (int ch = 0; ch < channels; ++ch) {
      float s = src[f * channels + ch];
      m_hist[ch][m_pos] = s;
      m_hist[ch][m_pos + kTaps] = s;
    }
    m_pos = m_pos + 1 == kTaps ? 0 : m_pos + 1;

    m_odd = !m_odd;
    if (m_odd) continue;  // one output per two inputs

    for (int ch = 0; ch < channels; ++ch) {
      const float* w = &m_hist[ch][m_pos];  // w[0] oldest .. w[kTaps-1] newest
      float acc = 0.5f * w[kCentre];
      for (int k = 0; k < (kCentre + 1) / 2; ++k) {
        int off = 2 * k + 1;
        acc += kCoeffs[k] * (w[kCentre - off] + w[kCentre + off]);
      }
      dst[out * channels + ch] = saturate(acc);
    }
    ++out;
  }
  return out;
}
