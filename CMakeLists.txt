cmake_minimum_required(VERSION 3.22)
set(CMAKE_OSX_ARCHITECTURES arm64)
set(CMAKE_OSX_DEPLOYMENT_TARGET 11.0)
project(FMRadio VERSION 1.0.0)
set(CMAKE_CXX_STANDARD 17)

include(FetchContent)
FetchContent_Declare(JUCE
    GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
    GIT_TAG 8.0.14
    GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(JUCE)

juce_add_plugin(FMRadio
    PRODUCT_NAME "FM Radio"
    COMPANY_NAME "Homemade"
    PLUGIN_MANUFACTURER_CODE Home
    PLUGIN_CODE Fmrd
    FORMATS AU VST3
    IS_SYNTH TRUE
    NEEDS_MIDI_INPUT TRUE)

target_sources(FMRadio PRIVATE Plugin.cpp)
target_compile_definitions(FMRadio PUBLIC JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
target_link_libraries(FMRadio
    PRIVATE juce::juce_audio_utils
    PUBLIC juce::juce_recommended_config_flags)
