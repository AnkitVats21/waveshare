#include "audio_core/Resampler.h"

void LinearResampler::resample(const int16_t* src, size_t srcFrames,
                                int16_t* dst, size_t dstFrames, int channels) const {
    if (srcFrames == 0 || dstFrames == 0) return;
    float ratio = static_cast<float>(srcFrames) / static_cast<float>(dstFrames);
    for (size_t i = 0; i < dstFrames; ++i) {
        float src_pos = i * ratio;
        size_t idx = static_cast<size_t>(src_pos);
        float frac = src_pos - idx;
        size_t next_idx = (idx + 1 < srcFrames) ? (idx + 1) : idx;
        for (int ch = 0; ch < channels; ++ch) {
            float s0 = src[idx * channels + ch];
            float s1 = src[next_idx * channels + ch];
            dst[i * channels + ch] = static_cast<int16_t>(s0 + frac * (s1 - s0));
        }
    }
}

size_t computeResampledFrames(size_t srcFrames, uint32_t srcRate, uint32_t dstRate) {
    if (srcRate == 0) return 0;
    return static_cast<size_t>((static_cast<uint64_t>(srcFrames) * dstRate) / srcRate);
}

size_t StreamResampler::process(const int16_t* src, size_t n, uint32_t srcRate, uint32_t dstRate,
                                int16_t* dst, size_t dstMax) {
    if (n == 0 || srcRate == 0 || dstRate == 0) return 0;
    if (!m_have_prev) {
        m_pos = 0.0f;
        m_prev = src[0];
        m_have_prev = true;
    }
    const float step = static_cast<float>(srcRate) / static_cast<float>(dstRate);
    const float last = static_cast<float>(n - 1);
    size_t out = 0;
    while (m_pos <= last && out < dstMax) {
        const int i = static_cast<int>(m_pos >= 0.0f ? m_pos : m_pos - 1.0f);   // floor
        const float frac = m_pos - static_cast<float>(i);
        const float s0 = i < 0 ? m_prev : src[i];
        const float s1 = static_cast<size_t>(i + 1) < n ? src[i + 1] : src[n - 1];
        dst[out++] = static_cast<int16_t>(s0 + frac * (s1 - s0));
        m_pos += step;
    }
    // Re-base on the next chunk: src[n - 1] becomes position -1.
    m_pos -= static_cast<float>(n);
    if (m_pos < -1.0f) m_pos = -1.0f;   // output was cut at dstMax
    m_prev = src[n - 1];
    return out;
}
