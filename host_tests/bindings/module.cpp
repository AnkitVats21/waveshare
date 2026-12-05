#include "bindings.h"

NB_MODULE(waveshare_host, m) {
    m.doc() = "Waveshare host testing native bindings";

    init_sysdb(m);
    init_buffers(m);
    init_resampler(m);
    init_nexus_db(m);
    init_alerts(m);
    init_alarm(m);
    init_media(m);
    init_weather(m);
    init_profiles(m);
    init_mcp(m);
    init_framing(m);
    init_session_guard(m);
    init_tone(m);
    init_tools(m);
    init_session_rules(m);
    init_keys(m);
    init_announce(m);
    init_relay(m);
}
