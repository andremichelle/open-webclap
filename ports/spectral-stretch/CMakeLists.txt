# Spectral Stretch as a WebCLAP, the JUCE way: module.wasm is the desktop plugin's AudioProcessor behind the
# open-webclap JUCE kit, ui.wasm is the same processor (as the editor's stand-in) with the real editor.
#
#   source <emsdk>/emsdk_env.sh
#   emcmake cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DKIT_ROOT=<open-webclap checkout>
#   cmake --build build -j
cmake_minimum_required(VERSION 3.20)
project(spectralstretch-webclap LANGUAGES C CXX)

if(NOT EMSCRIPTEN)
    message(FATAL_ERROR "configure with emcmake (Emscripten toolchain)")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(KIT_ROOT "" CACHE PATH "open-webclap checkout (modules/, external/JUCE)")
if(NOT EXISTS "${KIT_ROOT}/modules/juce_webclap/juce_webclap.cmake")
    message(FATAL_ERROR "set -DKIT_ROOT to an open-webclap checkout")
endif()

set(SS "${CMAKE_CURRENT_LIST_DIR}/vendor/spectralstretch")
set(BUNDLE "${CMAKE_BINARY_DIR}/web/spectral-stretch.wclap")   # what scripts/build-spectral-stretch.sh packs
set(SS_ENGINE
    "${SS}/EngineCore.cpp" "${SS}/Analysis.cpp" "${SS}/Partials.cpp" "${SS}/Leakage.cpp" "${SS}/LowBand.cpp"
    "${SS}/ClosePair.cpp" "${SS}/ClosePairFit.cpp" "${SS}/Blur.cpp" "${SS}/Shaping.cpp")
set(SS_PROCESSOR "${SS}/PluginProcessor.cpp" ${SS_ENGINE})

set(JUCE_WEBCLAP_PLUGIN_DEFINITIONS
    JucePlugin_Name="Spectral Stretch"
    JucePlugin_Desc="Spectral Stretch"
    JucePlugin_Manufacturer="Kanaris"
    JucePlugin_VersionString="0.1.0"
    JucePlugin_IsSynth=0
    JucePlugin_WantsMidiInput=0
    JucePlugin_ProducesMidiOutput=0
    JucePlugin_IsMidiEffect=0
    JucePlugin_EditorRequiresKeyboardFocus=0)

include("${KIT_ROOT}/modules/juce_webclap/juce_webclap.cmake")

# ---------------------------------------------------------------------------------------------------------------
# module.wasm: the processor as a CLAP plugin, no editor
add_executable(module
    dsp_main.cpp
    "${KIT_ROOT}/modules/juce_webclap/juce_webclap_clap.cpp"
    "${KIT_ROOT}/modules/webclap/wasi_shim.cpp"
    ${SS_PROCESSOR})
target_include_directories(module PRIVATE "${SS}" "${KIT_ROOT}/external/clap/include")
target_compile_definitions(module PRIVATE SPECTRALSTRETCH_HEADLESS=1)
target_compile_options(module PRIVATE -Wno-deprecated-declarations)
# APVTS lives in juce_audio_processors; the GUI modules come along and the linker drops what the module never reaches
target_link_libraries(module PRIVATE juce_wasm)
target_link_options(module PRIVATE ${JUCE_WEBCLAP_DSP_LINK_OPTIONS})
set_target_properties(module PROPERTIES SUFFIX ".wasm" RUNTIME_OUTPUT_DIRECTORY "${BUNDLE}")

# ---------------------------------------------------------------------------------------------------------------
# ui.wasm: the same processor as the editor's stand-in, the real editor, the wasm platform layer and a font

set(SS_UI
    "${SS}/UiEditor.cpp" "${SS}/UiEditorLayout.cpp" "${SS}/UiGroupCard.cpp" "${SS}/UiLookAndFeel.cpp"
    "${SS}/UiSpectrograph.cpp" "${SS}/UiSpectroTrail.cpp" "${SS}/UiSpectroTrailDraw.cpp"
    "${SS}/UiWaveform.cpp" "${SS}/UiWaveformEnvelope.cpp")

set(GENERATED "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(FONT_DIR "${KIT_ROOT}/external/fonts")   # fetch-deps.py puts the fonts here
set(FONT_FILES "${FONT_DIR}/DejaVuSans.ttf" "${FONT_DIR}/DejaVuSans-Bold.ttf")
add_custom_command(
    OUTPUT "${GENERATED}/WebFonts.h" "${GENERATED}/WebFonts.cpp"
    COMMAND python3 "${KIT_ROOT}/scripts/binary_data.py" "${GENERATED}" WebFonts
            ${FONT_FILES}
    DEPENDS ${FONT_FILES} "${KIT_ROOT}/scripts/binary_data.py"
    VERBATIM)

add_executable(ui ui_main.cpp web_display.cpp ${SS_PROCESSOR} ${SS_UI} "${GENERATED}/WebFonts.cpp")
target_include_directories(ui PRIVATE "${SS}" "${GENERATED}" "${CMAKE_CURRENT_LIST_DIR}")
target_compile_definitions(ui PRIVATE SPECTRALSTRETCH_UI=1)
target_compile_options(ui PRIVATE -Wno-deprecated-declarations)
target_link_libraries(ui PRIVATE juce_wasm)
target_link_options(ui PRIVATE ${JUCE_WEBCLAP_UI_LINK_OPTIONS})
set_target_properties(ui PROPERTIES SUFFIX ".js" RUNTIME_OUTPUT_DIRECTORY "${BUNDLE}/ui")
