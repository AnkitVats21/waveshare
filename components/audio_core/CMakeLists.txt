idf_component_register(
    SRCS
        "src/SpeakerPlayback.cpp"
        "src/AudioOrchestrator.cpp"
        "src/AlertPlayer.cpp"
        "src/AlertMixer.cpp"
        "src/AlertTones.cpp"
        "src/MicCapture.cpp"
        "src/Resampler.cpp"
        "src/HalfBandDecimator.cpp"
        "src/WakeWordEngine.cpp"
    INCLUDE_DIRS
        "include"
    REQUIRES
        core_sysdb
        esp_codec_dev
        esp-sr
        esp_driver_i2s
        freertos
        esp_system
        esp_timer
        log
        heap
)

# The wake-word feed filters 4 channels at 32 kHz on the audio core; at the
# project's -Og the filter loop cost ~18% of core 1 (2026-12-12).
set_source_files_properties(src/HalfBandDecimator.cpp PROPERTIES COMPILE_OPTIONS "-O2")
