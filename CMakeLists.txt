# Copyright (c) 2026 Timur Maisuradze, SIA SixStarAudio
# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.22)
project(ssa_direct VERSION 1.0.0 LANGUAGES C CXX)

# Builds the example. To use the module in your own JUCE project, see README.md.
# An existing JUCE checkout is used with -DFETCHCONTENT_SOURCE_DIR_JUCE=/path/to/JUCE.
include(FetchContent)
FetchContent_Declare(JUCE
    GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
    GIT_TAG 8.0.9
    GIT_SHALLOW ON)
FetchContent_MakeAvailable(JUCE)

juce_add_module(${CMAKE_CURRENT_SOURCE_DIR}/modules/ssa_direct)

juce_add_console_app(ssa_direct_check PRODUCT_NAME "ssa-direct-check")
target_sources(ssa_direct_check PRIVATE examples/check/main.cpp)
target_compile_definitions(ssa_direct_check PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(ssa_direct_check PRIVATE
    ssa_direct
    juce::juce_audio_devices
    juce::juce_recommended_config_flags
    juce::juce_recommended_warning_flags)
