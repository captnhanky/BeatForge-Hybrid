cmake_minimum_required(VERSION 3.22)
project(BeatForge VERSION 0.1.0 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
include(FetchContent)
FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git GIT_TAG 8.0.10 GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(JUCE)
juce_add_plugin(BeatForge
    COMPANY_NAME CaptnHanky
    BUNDLE_ID com.captnhanky.beatforge
    PLUGIN_MANUFACTURER_CODE CpHy
    PLUGIN_CODE BtFg
    FORMATS VST3 AU
    PRODUCT_NAME "BeatForge"
    IS_SYNTH TRUE
    NEEDS_MIDI_INPUT TRUE
    NEEDS_MIDI_OUTPUT FALSE
    IS_MIDI_EFFECT FALSE
    COPY_PLUGIN_AFTER_BUILD FALSE)
juce_generate_juce_header(BeatForge)
target_sources(BeatForge PRIVATE Source/Plugin.cpp)
target_compile_definitions(BeatForge PUBLIC JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
target_link_libraries(BeatForge PRIVATE juce::juce_audio_utils juce::juce_dsp juce::juce_audio_formats juce::juce_gui_extra juce::juce_recommended_config_flags juce::juce_recommended_warning_flags)
