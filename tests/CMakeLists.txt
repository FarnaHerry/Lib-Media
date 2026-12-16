if (ANDROID)
    set(MEDIA_TEST_FRAMEWORK HuxerUI::huxerui)
else ()
    set(MEDIA_TEST_FRAMEWORK HuxerUI::huxerui_static)
endif ()

if (IOS)
    set(IOS_PREVIEW_SOURCE "${PROJECT_SOURCE_DIR}/examples/preview/platform/ios/decoded_preview_ios.mm")
    set_source_files_properties("${IOS_PREVIEW_SOURCE}" PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
endif ()

if ((ANDROID OR APPLE OR EMSCRIPTEN OR WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux") AND HuxerUI_DIR AND NOT TARGET HuxerUI::testing)
    find_package(HuxerUI CONFIG QUIET COMPONENTS static testing)
endif ()

if ((ANDROID OR APPLE OR EMSCRIPTEN OR WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux") AND TARGET HuxerUI::testing)
    set(MEDIA_PREVIEW_SOURCE_DIR "${PROJECT_SOURCE_DIR}/examples/preview/src")
    set(MEDIA_PREVIEW_FIXTURES "${CMAKE_CURRENT_BINARY_DIR}/preview-fixtures")
    configure_file(fixtures/container/preview-avc-aac.mp4
            "${MEDIA_PREVIEW_FIXTURES}/raw/preview-avc-aac.mp4" COPYONLY)
    add_executable(media_container_preview_tests container_preview.cpp
            "${MEDIA_PREVIEW_SOURCE_DIR}/decoded_clip.cpp" "${MEDIA_PREVIEW_SOURCE_DIR}/decoded_audio.cpp"
            "${MEDIA_PREVIEW_SOURCE_DIR}/frame_texture.cpp")
    target_compile_definitions(media_container_preview_tests PRIVATE MEDIA_PREVIEW_TEST_EXPORTS=1)
    target_link_libraries(media_container_preview_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK} HuxerUI::testing)
    target_compile_features(media_container_preview_tests PRIVATE cxx_std_20)
    set_target_properties(media_container_preview_tests PROPERTIES CXX_EXTENSIONS OFF)
    target_include_directories(media_container_preview_tests PRIVATE "${MEDIA_PREVIEW_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src/format")
    if (IOS)
        set_target_properties(media_container_preview_tests PROPERTIES OBJCXX_STANDARD 20)
        target_sources(media_container_preview_tests PRIVATE "${IOS_PREVIEW_SOURCE}")
        target_include_directories(media_container_preview_tests PRIVATE "${PROJECT_SOURCE_DIR}/platform/ios/src")
    elseif (APPLE)
        set_target_properties(media_container_preview_tests PROPERTIES OBJCXX_STANDARD 20)
        target_sources(media_container_preview_tests PRIVATE media_readback_macos.mm)
        set_source_files_properties(media_readback_macos.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_include_directories(media_container_preview_tests PRIVATE "${PROJECT_SOURCE_DIR}/platform/macos/src")
    elseif (WIN32)
        target_compile_definitions(media_container_preview_tests PRIVATE NOMINMAX)
        target_include_directories(media_container_preview_tests PRIVATE "${PROJECT_SOURCE_DIR}/platform/windows/src")
    elseif (ANDROID)
        target_include_directories(media_container_preview_tests PRIVATE "${PROJECT_SOURCE_DIR}/platform/android/src/main/cpp")
        target_link_libraries(media_container_preview_tests PRIVATE GLESv3)
        target_link_options(media_container_preview_tests PRIVATE
                "LINKER:--wrap=AMediaCodec_createDecoderByType" "LINKER:--wrap=AMediaCodec_delete"
                "LINKER:--wrap=glDrawArrays" "LINKER:--wrap=glReadPixels")
    endif ()
    huxerui_add_resources(media_container_preview_tests ROOT "${MEDIA_PREVIEW_FIXTURES}" NAMESPACE fixture)
    if (EMSCRIPTEN)
        target_include_directories(media_container_preview_tests PRIVATE "${PROJECT_SOURCE_DIR}/platform/web/src")
        target_compile_definitions(media_container_preview_tests PRIVATE MEDIA_FIXTURES="/fixtures/container")
        foreach (fixture IN ITEMS preview-avc-aac.mp4 tagged-mp3.mp3 tagged-aac.m4a fragmented-aac.m4a preview-hevc-main.mp4
                webm-vp8-opus.webm preview-vp9-opus-no-cues.webm mkv-hevc-aac.mkv
                preview-av1.webm preview-av1.mkv preview-av1.mp4
                preview-pcm.aiff preview-pcm.caf tagged-alac.m4a trimmed-alac.caf alac-edit-8821.m4a alac-edit-8813.m4a
                preview-pcm.w64 preview-vorbis.ogg surround-51.flac surround-71.flac surround-opus.ogg surround-vorbis.ogg)
            target_link_options(media_container_preview_tests PRIVATE
                    "SHELL:--preload-file \"${CMAKE_CURRENT_SOURCE_DIR}/fixtures/container/${fixture}@/fixtures/container/${fixture}\"")
        endforeach ()
        target_link_options(media_container_preview_tests PRIVATE
                "-sASYNCIFY=1" "-sALLOW_MEMORY_GROWTH=1" "-sEXPORTED_FUNCTIONS=['_main']")
        set_target_properties(media_container_preview_tests PROPERTIES SUFFIX ".js")
        configure_file(container_preview_wasm.html "${CMAKE_CURRENT_BINARY_DIR}/container_preview_wasm.html" COPYONLY)
    else ()
        target_compile_definitions(media_container_preview_tests PRIVATE MEDIA_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/container")
        if (NOT IOS AND NOT ANDROID)
            add_test(NAME media_container_preview COMMAND media_container_preview_tests)
            add_test(NAME media_audio_containers COMMAND media_container_preview_tests --audio-containers)
            add_test(NAME media_video_texture_selection COMMAND media_container_preview_tests --video-texture-selection)
            set_tests_properties(media_container_preview media_audio_containers PROPERTIES TIMEOUT 180)
        endif ()
    endif ()
endif ()

if (WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux" OR (APPLE AND NOT IOS))
    add_executable(media_container_contract_tests container_contract.cpp)
    target_link_libraries(media_container_contract_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_container_contract_tests PRIVATE cxx_std_20)
    target_include_directories(media_container_contract_tests PRIVATE "${PROJECT_SOURCE_DIR}/src")
    target_compile_definitions(media_container_contract_tests PRIVATE
            MEDIA_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
    add_test(NAME media_container_contract COMMAND media_container_contract_tests)
endif ()

if (ANDROID OR APPLE OR WIN32)
    add_executable(media_video_gpu_tests video_gpu.cpp)
    target_link_libraries(media_video_gpu_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_video_gpu_tests PRIVATE cxx_std_20)
    target_include_directories(media_video_gpu_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/format")
    if (APPLE)
        set_source_files_properties(video_gpu.cpp PROPERTIES LANGUAGE OBJCXX COMPILE_OPTIONS "-fobjc-arc")
        set_target_properties(media_video_gpu_tests PROPERTIES OBJCXX_STANDARD 20)
    endif ()
    if (WIN32)
        target_compile_definitions(media_video_gpu_tests PRIVATE NOMINMAX)
        target_link_libraries(media_video_gpu_tests PRIVATE d3d11 psapi)
    endif ()
    if (ANDROID)
        target_link_libraries(media_video_gpu_tests PRIVATE EGL GLESv3)
        target_link_options(media_video_gpu_tests PRIVATE "LINKER:--wrap=AMediaCodec_createDecoderByType"
                "LINKER:--wrap=AMediaCodec_getOutputBuffer" "LINKER:--wrap=glReadPixels")
    elseif (NOT IOS)
        add_test(NAME media_video_gpu_avc COMMAND media_video_gpu_tests
                "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/container/preview-avc-aac.mp4" - gpu)
        add_test(NAME media_video_gpu_hevc COMMAND media_video_gpu_tests
                "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/container/preview-hevc-main.mp4" - gpu)
        add_test(NAME media_video_texture_avc COMMAND media_video_gpu_tests
                "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/container/preview-avc-aac.mp4" - texture)
        add_test(NAME media_video_texture_hevc COMMAND media_video_gpu_tests
                "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/container/preview-hevc-main.mp4" - texture)
        set_tests_properties(media_video_gpu_avc media_video_gpu_hevc media_video_texture_avc media_video_texture_hevc
                PROPERTIES TIMEOUT 90)
        if (WIN32)
            set_tests_properties(media_video_gpu_avc media_video_gpu_hevc media_video_texture_avc media_video_texture_hevc
                    PROPERTIES SKIP_RETURN_CODE 77)
        endif ()
    endif ()
endif ()

add_executable(media_contract_tests contract.cpp)
target_link_libraries(media_contract_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
target_compile_features(media_contract_tests PRIVATE cxx_std_20)
target_include_directories(media_contract_tests PRIVATE "${PROJECT_SOURCE_DIR}/src")
add_test(NAME media_contract COMMAND media_contract_tests)

add_executable(media_library_contract_tests library_contract.cpp)
target_link_libraries(media_library_contract_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
target_compile_features(media_library_contract_tests PRIVATE cxx_std_20)
target_include_directories(media_library_contract_tests PRIVATE "${PROJECT_SOURCE_DIR}/src")
add_test(NAME media_library_contract COMMAND media_library_contract_tests)

find_program(MEDIA_NODE_EXECUTABLE node)
if (MEDIA_NODE_EXECUTABLE AND EXISTS "${HUXERUI_HOME}/lib/cmake/HuxerUI/HuxerUIWebPlatformRegistry.js")
    add_test(NAME media_web_contract
            COMMAND "${MEDIA_NODE_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/web_contract.cjs" "${HUXERUI_HOME}")
endif ()

if (WIN32)
    add_executable(media_windows_playback_tests windows_playback.cpp)
    target_link_libraries(media_windows_playback_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_windows_playback_tests PRIVATE cxx_std_20)
    target_include_directories(media_windows_playback_tests PRIVATE "${PROJECT_SOURCE_DIR}/src")
    add_test(NAME media_windows_playback COMMAND media_windows_playback_tests)
    set_tests_properties(media_windows_playback PROPERTIES TIMEOUT 15)

    add_executable(media_windows_video windows_video.cpp)
    target_compile_definitions(media_windows_video PRIVATE NOMINMAX)
    target_link_libraries(media_windows_video PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_windows_video PRIVATE cxx_std_20)
    target_include_directories(media_windows_video PRIVATE "${PROJECT_SOURCE_DIR}/src"
            "${PROJECT_SOURCE_DIR}/platform/windows/src")
    add_test(NAME media_windows_video_geometry COMMAND media_windows_video)
    add_test(NAME media_windows_video_playback COMMAND media_windows_video
            "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/container/preview-avc-aac.mp4")
    add_test(NAME media_windows_video_ui_starvation COMMAND media_windows_video --ui-animation
            "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/container/preview-avc-aac.mp4")
    set_tests_properties(media_windows_video_playback media_windows_video_ui_starvation
            PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)

    add_executable(media_windows_smoke windows_smoke.cpp)
    target_compile_definitions(media_windows_smoke PRIVATE NOMINMAX)
    target_link_libraries(media_windows_smoke PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_windows_smoke PRIVATE cxx_std_20)
    target_include_directories(media_windows_smoke PRIVATE "${PROJECT_SOURCE_DIR}/src")
    add_test(NAME media_windows_audio COMMAND media_windows_smoke)
    set_tests_properties(media_windows_audio PROPERTIES TIMEOUT 30)
endif ()

if (NOT EMSCRIPTEN AND (APPLE OR ANDROID OR WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    add_executable(media_video_encoder_native_tests video_encoder_native.cpp)
    target_link_libraries(media_video_encoder_native_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_video_encoder_native_tests PRIVATE cxx_std_20)
    add_test(NAME media_video_encoder_native COMMAND media_video_encoder_native_tests)
    if (NOT ANDROID AND NOT IOS)
        add_test(NAME media_video_format_extensions COMMAND media_video_encoder_native_tests
                --format-extensions "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/container")
        set_tests_properties(media_video_format_extensions PROPERTIES TIMEOUT 120)
    endif ()
    set_tests_properties(media_video_encoder_native PROPERTIES TIMEOUT 180)

    add_executable(media_audio_encoder_native_tests audio_encoder_native.cpp)
    target_link_libraries(media_audio_encoder_native_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_audio_encoder_native_tests PRIVATE cxx_std_20)
    add_test(NAME media_audio_encoder_native COMMAND media_audio_encoder_native_tests)
    set_tests_properties(media_audio_encoder_native PROPERTIES TIMEOUT 90)

    add_executable(media_codec_native_tests codec_native.cpp)
    target_link_libraries(media_codec_native_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_codec_native_tests PRIVATE cxx_std_20)
    target_compile_definitions(media_codec_native_tests PRIVATE MEDIA_CODEC_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/codec")
    if (ANDROID)
        target_link_options(media_codec_native_tests PRIVATE
                "LINKER:--wrap=AMediaCodec_dequeueOutputBuffer" "LINKER:--wrap=AMediaCodec_getOutputBuffer")
    elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_include_directories(media_codec_native_tests PRIVATE "${PROJECT_SOURCE_DIR}/src")
    endif ()
    add_test(NAME media_codec_native COMMAND media_codec_native_tests)
    set_tests_properties(media_codec_native PROPERTIES TIMEOUT 90)
    add_test(NAME media_codec_native_vp8 COMMAND media_codec_native_tests --video
            "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/container/webm-vp8-opus.webm")
    add_test(NAME media_codec_native_vp9 COMMAND media_codec_native_tests --video
            "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/container/preview-vp9-opus-no-cues.webm")
    set_tests_properties(media_codec_native_vp8 media_codec_native_vp9 PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
    if (WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
        foreach (sample IN ITEMS tagged-mp3.mp3 tagged-flac.flac preview-opus.ogg)
            get_filename_component(codec "${sample}" LAST_EXT)
            string(SUBSTRING "${codec}" 1 -1 codec)
            if (codec STREQUAL "ogg")
                set(codec opus)
            endif ()
            add_test(NAME media_codec_native_${codec} COMMAND media_codec_native_tests --audio
                    "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/container/${sample}")
            set_tests_properties(media_codec_native_${codec} PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
        endforeach ()
    endif ()
endif ()

add_executable(media_codec_contract_tests codec_contract.cpp)
target_link_libraries(media_codec_contract_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
target_compile_features(media_codec_contract_tests PRIVATE cxx_std_20)
target_include_directories(media_codec_contract_tests PRIVATE "${PROJECT_SOURCE_DIR}/src")
if (WIN32)
    target_compile_definitions(media_codec_contract_tests PRIVATE NOMINMAX)
    target_include_directories(media_codec_contract_tests PRIVATE "${PROJECT_SOURCE_DIR}/platform/windows/src")
endif ()
add_test(NAME media_codec_contract COMMAND media_codec_contract_tests)
set_tests_properties(media_codec_contract PROPERTIES TIMEOUT 30)

add_executable(media_codec_capabilities_tests codec_capabilities.cpp)
target_link_libraries(media_codec_capabilities_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
target_compile_features(media_codec_capabilities_tests PRIVATE cxx_std_20)
if (EMSCRIPTEN)
    target_link_options(media_codec_capabilities_tests PRIVATE "-sASYNCIFY=1" "-sASSERTIONS=1"
            "-sALLOW_MEMORY_GROWTH=1" "-sEXPORTED_FUNCTIONS=['_main']"
            "-sEXPORTED_RUNTIME_METHODS=['callMain']")
    set_target_properties(media_codec_capabilities_tests PROPERTIES SUFFIX ".js")
    configure_file(codec_capabilities_wasm.html "${CMAKE_CURRENT_BINARY_DIR}/codec_capabilities_wasm.html" COPYONLY)
else ()
    add_test(NAME media_codec_capabilities COMMAND media_codec_capabilities_tests)
    set_tests_properties(media_codec_capabilities PROPERTIES TIMEOUT 35)

    add_executable(media_codec_capabilities_contract_tests codec_capabilities_contract.cpp)
    target_link_libraries(media_codec_capabilities_contract_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_codec_capabilities_contract_tests PRIVATE cxx_std_20)
    target_include_directories(media_codec_capabilities_contract_tests PRIVATE "${PROJECT_SOURCE_DIR}/src")
    add_test(NAME media_codec_capabilities_contract COMMAND media_codec_capabilities_contract_tests)
    set_tests_properties(media_codec_capabilities_contract PROPERTIES TIMEOUT 25)
endif ()

if (MEDIA_NODE_EXECUTABLE)
    add_test(NAME media_codec_capabilities_web_contract
            COMMAND "${MEDIA_NODE_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/codec_capabilities_web_contract.cjs")
    add_test(NAME media_video_encoder_web_contract
            COMMAND "${MEDIA_NODE_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/video_encoder_web_contract.cjs")
    add_test(NAME media_audio_encoder_web_contract
            COMMAND "${MEDIA_NODE_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/audio_encoder_web_contract.cjs")
    add_test(NAME media_codec_web_contract
            COMMAND "${MEDIA_NODE_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/codec_web_contract.cjs")
    add_test(NAME media_playback_web_contract
            COMMAND "${MEDIA_NODE_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/playback_web_contract.cjs")
endif ()

if (EMSCRIPTEN)
    add_executable(media_video_encoder_web_native video_encoder_native.cpp)
    target_link_libraries(media_video_encoder_web_native PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_video_encoder_web_native PRIVATE cxx_std_20)
    target_compile_options(media_video_encoder_web_native PRIVATE "-O1")
    target_link_options(media_video_encoder_web_native PRIVATE "-O1" "-sASYNCIFY=1" "-sASYNCIFY_STACK_SIZE=16384" "-sASSERTIONS=1"
            "-sALLOW_MEMORY_GROWTH=1" "-sEXPORTED_FUNCTIONS=['_main']")
    set_target_properties(media_video_encoder_web_native PROPERTIES SUFFIX ".js")
    configure_file(video_encoder_wasm.html "${CMAKE_CURRENT_BINARY_DIR}/video_encoder_wasm.html" COPYONLY)

    add_executable(media_audio_encoder_web_native audio_encoder_native.cpp)
    target_link_libraries(media_audio_encoder_web_native PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_audio_encoder_web_native PRIVATE cxx_std_20)
    target_compile_options(media_audio_encoder_web_native PRIVATE "-O1")
    target_link_options(media_audio_encoder_web_native PRIVATE "-O1" "-sASYNCIFY=1" "-sASYNCIFY_STACK_SIZE=16384" "-sALLOW_MEMORY_GROWTH=1"
            "-sEXPORTED_FUNCTIONS=['_main']")
    set_target_properties(media_audio_encoder_web_native PROPERTIES SUFFIX ".js")
    configure_file(audio_encoder_wasm.html "${CMAKE_CURRENT_BINARY_DIR}/audio_encoder_wasm.html" COPYONLY)

    add_executable(media_codec_web_native codec_web_native.cpp)
    target_link_libraries(media_codec_web_native PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_codec_web_native PRIVATE cxx_std_20)
    target_link_options(media_codec_web_native PRIVATE
            "SHELL:--preload-file \"${CMAKE_CURRENT_SOURCE_DIR}/fixtures/codec@/fixtures\""
            "-sALLOW_MEMORY_GROWTH=1" "-sEXIT_RUNTIME=0" "-sEXPORTED_FUNCTIONS=['_main']")
    set_target_properties(media_codec_web_native PROPERTIES SUFFIX ".js")
    configure_file(codec_wasm.html "${CMAKE_CURRENT_BINARY_DIR}/codec_wasm.html" COPYONLY)

    set(MEDIA_PREVIEW_SOURCE_DIR "${PROJECT_SOURCE_DIR}/examples/preview/src")
    add_executable(media_playback_web_native playback_web_native.cpp frame_texture_contract.cpp
            "${MEDIA_PREVIEW_SOURCE_DIR}/frame_texture.cpp")
    target_link_libraries(media_playback_web_native PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_playback_web_native PRIVATE cxx_std_20)
    target_include_directories(media_playback_web_native PRIVATE "${MEDIA_PREVIEW_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/platform/web/src")
    target_link_options(media_playback_web_native PRIVATE "-sFORCE_FILESYSTEM=1"
            "-sEXPORTED_RUNTIME_METHODS=addRunDependency,removeRunDependency,stringToNewUTF8")
    configure_file(playback_wasm.html "${CMAKE_CURRENT_BINARY_DIR}/playback_wasm.html" COPYONLY)
endif ()

if (ANDROID OR APPLE OR WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(media_playback_native_tests playback_native.cpp)
    target_link_libraries(media_playback_native_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_playback_native_tests PRIVATE cxx_std_20)
    target_compile_definitions(media_playback_native_tests PRIVATE MEDIA_CODEC_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/codec")
    if (IOS)
        set_source_files_properties(playback_native.cpp PROPERTIES LANGUAGE OBJCXX COMPILE_OPTIONS "-fobjc-arc")
        set_target_properties(media_playback_native_tests PROPERTIES OBJCXX_STANDARD 20)
        target_link_libraries(media_playback_native_tests PRIVATE "-framework AVFoundation")
    endif ()
    add_test(NAME media_playback_native COMMAND media_playback_native_tests)
    set_tests_properties(media_playback_native PROPERTIES TIMEOUT 35)

    set(MEDIA_PREVIEW_SOURCE_DIR "${PROJECT_SOURCE_DIR}/examples/preview/src")
    add_executable(media_frame_texture_contract_tests frame_texture_contract.cpp
            "${MEDIA_PREVIEW_SOURCE_DIR}/frame_texture.cpp")
    target_link_libraries(media_frame_texture_contract_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_frame_texture_contract_tests PRIVATE cxx_std_20)
    set_target_properties(media_frame_texture_contract_tests PROPERTIES CXX_EXTENSIONS OFF)
    target_include_directories(media_frame_texture_contract_tests PRIVATE "${MEDIA_PREVIEW_SOURCE_DIR}")
    if (ANDROID)
        target_include_directories(media_frame_texture_contract_tests PRIVATE "${PROJECT_SOURCE_DIR}/platform/android/src/main/cpp")
        target_link_libraries(media_frame_texture_contract_tests PRIVATE EGL GLESv3)
    elseif (IOS)
        set_target_properties(media_frame_texture_contract_tests PROPERTIES OBJCXX_STANDARD 20)
        target_sources(media_frame_texture_contract_tests PRIVATE "${IOS_PREVIEW_SOURCE}")
        target_include_directories(media_frame_texture_contract_tests PRIVATE "${PROJECT_SOURCE_DIR}/platform/ios/src")
        target_link_libraries(media_frame_texture_contract_tests PRIVATE "-framework AVFoundation" "-framework CoreVideo")
    elseif (APPLE)
        target_include_directories(media_frame_texture_contract_tests PRIVATE "${PROJECT_SOURCE_DIR}/platform/macos/src")
        target_link_libraries(media_frame_texture_contract_tests PRIVATE "-framework CoreVideo")
    elseif (WIN32)
        target_include_directories(media_frame_texture_contract_tests PRIVATE "${PROJECT_SOURCE_DIR}/platform/windows/src")
        target_compile_definitions(media_frame_texture_contract_tests PRIVATE NOMINMAX)
    endif ()
    add_test(NAME media_frame_texture_contract COMMAND media_frame_texture_contract_tests)
endif ()

if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(media_linux_playback_tests linux_playback.cpp)
    target_link_libraries(media_linux_playback_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_linux_playback_tests PRIVATE cxx_std_20)
    target_include_directories(media_linux_playback_tests PRIVATE "${PROJECT_SOURCE_DIR}/src")
    add_test(NAME media_linux_playback COMMAND media_linux_playback_tests)
    set_tests_properties(media_linux_playback PROPERTIES TIMEOUT 20)
    add_test(NAME media_linux_playback_missing_server COMMAND media_linux_playback_tests --missing-server)
    set_tests_properties(media_linux_playback_missing_server PROPERTIES TIMEOUT 10
            ENVIRONMENT "PULSE_SERVER=unix:/nonexistent/lib-media-pulse-server")
endif ()

if (NOT EMSCRIPTEN)
    add_executable(media_video_encoder_contract_tests video_encoder_contract.cpp)
    target_link_libraries(media_video_encoder_contract_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_video_encoder_contract_tests PRIVATE cxx_std_20)
    target_include_directories(media_video_encoder_contract_tests PRIVATE "${PROJECT_SOURCE_DIR}/src"
            "${PROJECT_SOURCE_DIR}/platform/android/src/main/cpp")
    add_test(NAME media_video_encoder_contract COMMAND media_video_encoder_contract_tests)
    set_tests_properties(media_video_encoder_contract PROPERTIES TIMEOUT 40)

    add_executable(media_audio_encoder_contract_tests audio_encoder_contract.cpp)
    target_link_libraries(media_audio_encoder_contract_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_audio_encoder_contract_tests PRIVATE cxx_std_20)
    target_include_directories(media_audio_encoder_contract_tests PRIVATE "${PROJECT_SOURCE_DIR}/src")
    target_compile_definitions(media_audio_encoder_contract_tests PRIVATE
            $<$<BOOL:${HUXERUI_MEDIA_ENABLE_FLAC_ENCODER}>:MEDIA_HAS_FLAC_ENCODER=1>
            $<$<BOOL:${HUXERUI_MEDIA_ENABLE_MP3_ENCODER}>:MEDIA_HAS_MP3_ENCODER=1>)
    add_test(NAME media_audio_encoder_contract COMMAND media_audio_encoder_contract_tests)
    set_tests_properties(media_audio_encoder_contract PROPERTIES TIMEOUT 35)

    add_executable(media_playback_contract_tests playback_contract.cpp)
    target_link_libraries(media_playback_contract_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_playback_contract_tests PRIVATE cxx_std_20)
    target_include_directories(media_playback_contract_tests PRIVATE "${PROJECT_SOURCE_DIR}/src")
    add_test(NAME media_playback_contract COMMAND media_playback_contract_tests)
    set_tests_properties(media_playback_contract PROPERTIES TIMEOUT 25)

    add_executable(media_video_scheduler_contract_tests video_scheduler_contract.cpp)
    target_link_libraries(media_video_scheduler_contract_tests PRIVATE huxerui_media ${MEDIA_TEST_FRAMEWORK})
    target_compile_features(media_video_scheduler_contract_tests PRIVATE cxx_std_20)
    target_include_directories(media_video_scheduler_contract_tests PRIVATE "${PROJECT_SOURCE_DIR}/src")
    add_test(NAME media_video_scheduler_contract COMMAND media_video_scheduler_contract_tests)
endif ()
