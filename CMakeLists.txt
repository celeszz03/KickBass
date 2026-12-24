cmake_minimum_required(VERSION 3.22)
project(KickBass VERSION 0.1.0 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
include(FetchContent)
FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git GIT_TAG 8.0.4 GIT_SHALLOW ON)
FetchContent_MakeAvailable(JUCE)
juce_add_plugin(KickBass
  PRODUCT_NAME "KickBass Balancer" COMPANY_NAME "MyStudio"
  PLUGIN_MANUFACTURER_CODE Mstd PLUGIN_CODE Kbb1 FORMATS VST3)
target_sources(KickBass PRIVATE Source/Plugin.cpp)
target_compile_definitions(KickBass PUBLIC JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
target_link_libraries(KickBass PRIVATE juce::juce_audio_utils juce::juce_dsp
  PUBLIC juce::juce_recommended_config_flags)
