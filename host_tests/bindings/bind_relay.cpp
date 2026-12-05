#include "bindings.h"
#include "hub_link/RelayPolicy.h"
#include <nanobind/stl/string.h>

void init_relay(nb::module_& m) {
    auto r = m.def_submodule("relay", "The relay role's policy (RelayPolicy.h)");
    r.def("normalize_host", &Services::relay::normalizeHost);
    r.def("allowed", &Services::relay::allowed);
    r.def("public_v4", [](nb::bytes a) {
        if (a.size() != 4) throw nb::value_error("4 bytes");
        return Services::relay::publicV4(reinterpret_cast<const uint8_t*>(a.c_str()));
    });
    r.def("public_v6", [](nb::bytes a) {
        if (a.size() != 16) throw nb::value_error("16 bytes");
        return Services::relay::publicV6(reinterpret_cast<const uint8_t*>(a.c_str()));
    });
}
