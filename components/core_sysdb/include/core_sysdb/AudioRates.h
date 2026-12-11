#pragma once

// Onboard ES8311/ES7210 codec + I2S_NUM_1 clock (mic capture shares this bus).
#define LOCAL_SAMPLE_RATE 32000

// The alert clips' rate (chimes, decoded and synthesized at boot). The mixer
// writes at the codec's current rate (audio_core/OutputRate.h): 32 kHz, or
// 48 kHz in speaker mode, converting each track as needed.
#define MIXER_SAMPLE_RATE LOCAL_SAMPLE_RATE

// The music track's rate: the decoder's output, Opus's native rate, so music
// isn't resampled at all in speaker mode (48 kHz) and once in normal mode.
#define MEDIA_SAMPLE_RATE 48000
