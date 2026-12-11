#pragma once

#include <cstddef>
#include <cstdint>

// Shared linear-interpolation PCM resampling, used by every audio producer
// that needs to convert between sample rates (Voice upsample, Alert/Media
// decode, wake-word mic downsample, onboard-speaker downsample).
class IResampler {
public:
  virtual ~IResampler() = default;

  // src/dst are interleaved int16 PCM, `channels` samples per frame.
  virtual void resample(const int16_t* src, size_t srcFrames,
                         int16_t* dst, size_t dstFrames, int channels) const = 0;
};

class LinearResampler : public IResampler {
public:
  void resample(const int16_t* src, size_t srcFrames,
                int16_t* dst, size_t dstFrames, int channels) const override;
};

// Frame count that resampling srcFrames from srcRate to dstRate produces.
size_t computeResampledFrames(size_t srcFrames, uint32_t srcRate, uint32_t dstRate);

// Linear interpolation for a stream that arrives in uneven chunks (the
// music track): it carries the position and the last sample across calls,
// so chunk sizes don't add clicks or drift. reset() when the stream or the
// rates change.
class StreamResampler {
public:
  void reset() { m_pos = 0.0f; m_have_prev = false; }

  // Converts n mono samples from srcRate to dstRate into dst (at most
  // dstMax; any more is dropped). Returns the samples written.
  size_t process(const int16_t* src, size_t n, uint32_t srcRate, uint32_t dstRate,
                 int16_t* dst, size_t dstMax);

private:
  float   m_pos = 0.0f;     // next output position; -1 = m_prev, 0 = src[0]
  int16_t m_prev = 0;
  bool    m_have_prev = false;
};
