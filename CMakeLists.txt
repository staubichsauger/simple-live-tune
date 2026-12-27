cmake_minimum_required(VERSION 3.22)

project(SimpleLiveTune VERSION 0.2.2 LANGUAGES C CXX)

# Single-configuration generators otherwise accept an empty build type and
# silently produce an unoptimized plugin. That is unsafe for low-buffer live
# use, so fresh build directories default to Release while still allowing an
# explicit Debug or RelWithDebInfo selection.
if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release RelWithDebInfo MinSizeRel)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(SIMPLELIVETUNE_BUILD_PLUGIN "Build the audio plug-in formats (fetches JUCE)" ON)
option(SIMPLELIVETUNE_BUILD_CLAP "Build the CLAP plug-in" ON)

add_library(simplelivetune_dsp
    src/dsp/Downsampler.cpp
    src/dsp/PitchDetector.cpp
    src/dsp/PitchShifter.cpp
    src/dsp/RatioSmoother.cpp
    src/dsp/ScaleMapper.cpp
    src/dsp/VibratoTracker.cpp
    src/engine/TuneEngine.cpp
)

target_include_directories(simplelivetune_dsp PUBLIC src)
set_target_properties(simplelivetune_dsp PROPERTIES POSITION_INDEPENDENT_CODE ON)

if(MSVC)
    target_compile_options(simplelivetune_dsp PRIVATE /W4)
else()
    target_compile_options(simplelivetune_dsp PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(offline_tune tools/offline_tune.cpp)
target_link_libraries(offline_tune PRIVATE simplelivetune_dsp)

enable_testing()

add_executable(test_pitch_detector tests/test_pitch_detector.cpp)
target_link_libraries(test_pitch_detector PRIVATE simplelivetune_dsp)
add_test(NAME pitch_detector COMMAND test_pitch_detector)

add_executable(test_pitch_shifter tests/test_pitch_shifter.cpp)
target_link_libraries(test_pitch_shifter PRIVATE simplelivetune_dsp)
add_test(NAME pitch_shifter COMMAND test_pitch_shifter)

add_executable(test_ratio_smoother tests/test_ratio_smoother.cpp)
target_link_libraries(test_ratio_smoother PRIVATE simplelivetune_dsp)
add_test(NAME ratio_smoother COMMAND test_ratio_smoother)

add_executable(test_engine tests/test_engine.cpp)
target_link_libraries(test_engine PRIVATE simplelivetune_dsp)
add_test(NAME engine COMMAND test_engine)

include(CheckIPOSupported)
check_ipo_supported(RESULT SIMPLELIVETUNE_IPO_SUPPORTED)
if(SIMPLELIVETUNE_IPO_SUPPORTED)
    set_property(TARGET
        simplelivetune_dsp
        offline_tune
        test_pitch_detector
        test_pitch_shifter
        test_ratio_smoother
        test_engine
        PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE
    )
endif()

if(SIMPLELIVETUNE_BUILD_PLUGIN)
    include(FetchContent)
    FetchContent_Declare(JUCE
        GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
        GIT_TAG 8.0.14
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(JUCE)

    set(SIMPLELIVETUNE_FORMATS VST3 Standalone)
    if(APPLE)
        list(APPEND SIMPLELIVETUNE_FORMATS AU)
    endif()

    juce_add_plugin(SimpleLiveTune
        COMPANY_NAME "staubichsauger"
        BUNDLE_ID "com.staubichsauger.simplelivetune"
        PLUGIN_MANUFACTURER_CODE Stau
        PLUGIN_CODE Sltn
        FORMATS ${SIMPLELIVETUNE_FORMATS}
        PRODUCT_NAME "Simple Live Tune"
        IS_SYNTH FALSE
        NEEDS_MIDI_INPUT FALSE
        NEEDS_MIDI_OUTPUT FALSE
        IS_MIDI_EFFECT FALSE
        MICROPHONE_PERMISSION_ENABLED TRUE
        MICROPHONE_PERMISSION_TEXT "Simple Live Tune needs microphone access to tune live audio input."
        COPY_PLUGIN_AFTER_BUILD TRUE
    )

    target_sources(SimpleLiveTune PRIVATE
        src/plugin/PluginProcessor.cpp
        src/plugin/PluginEditor.cpp
    )

    target_compile_definitions(SimpleLiveTune PUBLIC
        JUCE_WEB_BROWSER=0
        JUCE_USE_CURL=0
        JUCE_VST3_CAN_REPLACE_VST2=0
    )

    juce_generate_juce_header(SimpleLiveTune)

    target_link_libraries(SimpleLiveTune
        PRIVATE
            simplelivetune_dsp
            juce::juce_audio_utils
        PUBLIC
            juce::juce_recommended_config_flags
            juce::juce_recommended_lto_flags
            juce::juce_recommended_warning_flags
    )

    if(SIMPLELIVETUNE_BUILD_CLAP)
        # JUCE does not currently provide a CLAP wrapper. Keep this revision
        # pinned so builds remain reproducible.
        set(CLAP_JUCE_EXTENSIONS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(clap_juce_extensions
            GIT_REPOSITORY https://github.com/free-audio/clap-juce-extensions.git
            GIT_TAG c1a5ad025f95d01e03267857fa8276ebeed16500
            GIT_SUBMODULES clap-libs/clap clap-libs/clap-helpers
            GIT_SUBMODULES_RECURSE TRUE
        )
        FetchContent_MakeAvailable(clap_juce_extensions)

        clap_juce_extensions_plugin(TARGET SimpleLiveTune
            CLAP_ID "com.staubichsauger.simplelivetune"
            CLAP_FEATURES audio-effect pitch-shifter
        )
    endif()
endif()
