cmake_minimum_required(VERSION 3.22)
project(QuickVoice VERSION 1.0.0)

include(FetchContent)
FetchContent_Declare(JUCE
  GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
  GIT_TAG 8.0.4
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(JUCE)

juce_add_plugin(QuickVoice
  COMPANY_NAME "MyStudio"
  PLUGIN_MANUFACTURER_CODE Mystd
  PLUGIN_CODE Qvoi
  FORMATS VST3 Standalone
  PRODUCT_NAME "QuickVoice"
  IS_SYNTH FALSE
  NEEDS_MIDI_INPUT FALSE
  NEEDS_MIDI_OUTPUT FALSE
  COPY_PLUGIN_AFTER_BUILD FALSE)

target_sources(QuickVoice PRIVATE Source/QuickVoice.cpp)

target_compile_definitions(QuickVoice PUBLIC
  JUCE_WEB_BROWSER=0
  JUCE_USE_CURL=0
  JUCE_VST3_CAN_REPLACE_VST2=0)

target_link_libraries(QuickVoice
  PRIVATE juce::juce_audio_utils juce::juce_dsp
  PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_warning_flags)
