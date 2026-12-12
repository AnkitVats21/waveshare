"""HalfBandDecimator: 32 kHz -> 16 kHz with an anti-alias filter, for the
wake-word AFE feed (mics + AEC reference)."""
import math

import pytest
import waveshare_host as wh

FS = 32000
DELAY_IN = (wh.HalfBandDecimator.TAPS - 1) // 2  # 35 input samples


def tone(freq, n, amp=10000.0, phase=0.0):
    return [int(round(amp * math.sin(2 * math.pi * freq * i / FS + phase))) for i in range(n)]


def rms(xs):
    return math.sqrt(sum(x * x for x in xs) / len(xs)) if xs else 0.0


def gain_db(freq, amp=10000.0, n=8000):
    out = wh.HalfBandDecimator().process(tone(freq, n, amp), 1)
    steady = out[200:]  # past the filter's start-up
    in_rms = amp / math.sqrt(2)
    return 20 * math.log10(max(rms(steady), 1e-3) / in_rms)


def test_output_is_half_the_input():
    d = wh.HalfBandDecimator()
    assert len(d.process([0] * 320, 1)) == 160
    assert len(d.process([0] * 640, 4)) == 640 // 4 // 2 * 4


@pytest.mark.parametrize("freq", [100, 1000, 3000, 5000, 6500])
def test_passband_is_flat(freq):
    assert abs(gain_db(freq)) < 0.1


@pytest.mark.parametrize("freq", [9500, 11000, 12000, 14000, 15500])
def test_stopband_does_not_alias(freq):
    # What LinearResampler at 2:1 lets through at full level, folded to
    # 16000 - freq. The quantised 16-bit output limits what's measurable.
    assert gain_db(freq) < -60


def test_plain_decimation_would_alias():
    # The problem this fixes: every other sample of a 12 kHz tone is a full
    # level 4 kHz tone.
    x = tone(12000, 8000)
    assert rms(x[::2][200:]) > 0.9 * 10000 / math.sqrt(2)


def test_dc_has_unity_gain():
    out = wh.HalfBandDecimator().process([1000] * 400, 1)
    assert all(v == 1000 for v in out[60:])


def test_chunked_equals_whole():
    x = tone(1234, 4000)
    whole = wh.HalfBandDecimator().process(x, 1)
    d = wh.HalfBandDecimator()
    parts = []
    i = 0
    for size in [1, 7, 320, 33, 2, 999, 1]:
        parts += d.process(x[i:i + size], 1)
        i += size
    parts += d.process(x[i:], 1)
    assert parts == whole


def test_channels_are_independent_and_equally_delayed():
    n = 4000
    a, b, c, e = tone(500, n), tone(1500, n, 5000), [0] * n, tone(500, n)
    inter = [s for frame in zip(a, b, c, e) for s in frame]
    out = wh.HalfBandDecimator().process(inter, 4)
    mono_a = wh.HalfBandDecimator().process(a, 1)
    mono_b = wh.HalfBandDecimator().process(b, 1)
    assert out[0::4] == mono_a
    assert out[1::4] == mono_b
    assert all(v == 0 for v in out[2::4])
    assert out[3::4] == out[0::4]  # same input on two channels, same output


def test_delay_is_half_the_filter():
    # An impulse at input sample 2k comes out centred DELAY_IN input samples
    # later, i.e. at output index (2k + DELAY_IN) / 2 (between two outputs:
    # DELAY_IN is odd, so the two neighbours carry the peak).
    x = [0] * 400
    x[100] = 20000
    out = wh.HalfBandDecimator().process(x, 1)
    peak = max(range(len(out)), key=lambda i: abs(out[i]))
    centre = (100 + DELAY_IN) / 2  # 67.5
    assert abs(peak - centre) <= 0.5


def test_full_scale_saturates_instead_of_wrapping():
    # A full-scale square wave overshoots after filtering (Gibbs), so some
    # outputs must clip. The filter is linear: at half the level nothing
    # clips, and the full-scale output is that, doubled and clamped to 16
    # bits, never wrapped around to the other sign.
    half = wh.HalfBandDecimator().process(([16000] * 40 + [-16000] * 40) * 20, 1)
    full = wh.HalfBandDecimator().process(([32000] * 40 + [-32000] * 40) * 20, 1)
    assert max(full) == 32767 and min(full) == -32768
    for h, f in zip(half, full):
        assert abs(f - max(-32768, min(32767, 2 * h))) <= 2


def test_reset_clears_history():
    d = wh.HalfBandDecimator()
    d.process(tone(1000, 999), 1)  # leaves odd phase and history
    d.reset()
    assert d.process([0] * 100, 1) == [0] * 50


def test_too_many_channels_writes_nothing():
    assert wh.HalfBandDecimator().process([0] * 50, 5) == []
