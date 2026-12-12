#include "bindings.h"
#include "audio_core/Resampler.h"
#include "audio_core/HalfBandDecimator.h"
#include <nanobind/stl/vector.h>

void init_resampler(nb::module_& m) {
    nb::class_<LinearResampler>(m, "LinearResampler")
        .def(nb::init<>())
        .def("resample", [](LinearResampler& self, const std::vector<int16_t>& src,
                             size_t dst_frames, int channels) {
            size_t src_frames = channels > 0 ? src.size() / static_cast<size_t>(channels) : 0;
            std::vector<int16_t> dst(dst_frames * static_cast<size_t>(channels));
            self.resample(src.data(), src_frames, dst.data(), dst_frames, channels);
            return dst;
        }, nb::arg("src"), nb::arg("dst_frames"), nb::arg("channels") = 1);

    nb::class_<StreamResampler>(m, "StreamResampler")
        .def(nb::init<>())
        .def("reset", &StreamResampler::reset)
        .def("process", [](StreamResampler& self, const std::vector<int16_t>& src,
                           uint32_t src_rate, uint32_t dst_rate, size_t dst_max) {
            std::vector<int16_t> dst(dst_max);
            size_t n = self.process(src.data(), src.size(), src_rate, dst_rate, dst.data(), dst_max);
            dst.resize(n);
            return dst;
        }, nb::arg("src"), nb::arg("src_rate"), nb::arg("dst_rate"), nb::arg("dst_max") = 4096);

    nb::class_<HalfBandDecimator>(m, "HalfBandDecimator")
        .def(nb::init<>())
        .def("reset", &HalfBandDecimator::reset)
        .def("process", [](HalfBandDecimator& self, const std::vector<int16_t>& src, int channels) {
            size_t frames = channels > 0 ? src.size() / static_cast<size_t>(channels) : 0;
            std::vector<int16_t> dst((frames / 2 + 1) * static_cast<size_t>(channels > 0 ? channels : 1));
            size_t n = self.process(src.data(), frames, dst.data(), channels);
            dst.resize(n * static_cast<size_t>(channels > 0 ? channels : 0));
            return dst;
        }, nb::arg("src"), nb::arg("channels") = 1)
        .def_ro_static("TAPS", &HalfBandDecimator::kTaps)
        .def_ro_static("MAX_CHANNELS", &HalfBandDecimator::kMaxChannels);

    m.def("compute_resampled_frames", &computeResampledFrames,
          nb::arg("src_frames"), nb::arg("src_rate"), nb::arg("dst_rate"));
}
