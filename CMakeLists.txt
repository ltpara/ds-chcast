cmake_minimum_required(VERSION 3.24)

# Honour MSQUIC_ROOT when locating the MsQuic config package.
if(POLICY CMP0144)
    cmake_policy(SET CMP0144 NEW)
endif()

project(chast
    VERSION 0.1.0
    DESCRIPTION "Screen streaming stack modelled on RustDesk"
    LANGUAGES CXX)

if(NOT MSVC)
    message(FATAL_ERROR "chast currently supports the Windows DXGI backend only; use MSVC.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

option(CHAST_BUILD_TESTS "Build the capture test tools" ON)
set(CHAST_PORTABLE_HELPER_RELEASE_PUBKEY "" CACHE STRING
    "Ed25519 public key (43-character unpadded base64url) that signs the portable helper release manifest")
set(CHAST_PORTABLE_HELPER_RELEASE_KEY_ID "" CACHE STRING
    "Publisher key id (16 hexadecimal characters) embedded in the portable helper release manifest")
set(CHAST_PORTABLE_HELPER_RELEASE_KEYS "" CACHE STRING
    "Optional rotation set of pinned publishers as comma-separated key_id:public_key entries (at most eight); combined with the legacy single pair above")
set(CHAST_PORTABLE_HELPER_RELEASE_NAME "chast-host.exe" CACHE STRING
    "Release file name recorded in the portable helper release manifest")
if(CHAST_PORTABLE_HELPER_RELEASE_PUBKEY OR CHAST_PORTABLE_HELPER_RELEASE_KEYS)
    set(_chast_release_pins_configured 1)
else()
    set(_chast_release_pins_configured 0)
endif()
if(CHAST_PORTABLE_HELPER_RELEASE_PUBKEY OR CHAST_PORTABLE_HELPER_RELEASE_KEY_ID)
    if(NOT CHAST_PORTABLE_HELPER_RELEASE_PUBKEY OR
       NOT CHAST_PORTABLE_HELPER_RELEASE_KEY_ID)
        message(FATAL_ERROR
            "CHAST_PORTABLE_HELPER_RELEASE_PUBKEY and CHAST_PORTABLE_HELPER_RELEASE_KEY_ID must be set together")
    endif()
    string(LENGTH "${CHAST_PORTABLE_HELPER_RELEASE_PUBKEY}"
           _chast_release_pubkey_length)
    string(LENGTH "${CHAST_PORTABLE_HELPER_RELEASE_KEY_ID}"
           _chast_release_key_id_length)
    if(NOT _chast_release_pubkey_length EQUAL 43 OR
       NOT CHAST_PORTABLE_HELPER_RELEASE_PUBKEY MATCHES "^[A-Za-z0-9_-]+$")
        message(FATAL_ERROR
            "CHAST_PORTABLE_HELPER_RELEASE_PUBKEY must be exactly 43 unpadded base64url characters")
    endif()
    if(NOT _chast_release_key_id_length EQUAL 16 OR
       NOT CHAST_PORTABLE_HELPER_RELEASE_KEY_ID MATCHES "^[0-9a-f]+$")
        message(FATAL_ERROR
            "CHAST_PORTABLE_HELPER_RELEASE_KEY_ID must be exactly 16 lowercase hexadecimal characters")
    endif()
endif()
set(_chast_release_keys_value "")
if(CHAST_PORTABLE_HELPER_RELEASE_KEYS)
    # Accept a CMake list too, but normalize to the comma form the C++ parser
    # expects so the compile definition stays a single argument.
    string(REPLACE ";" "," _chast_release_keys
           "${CHAST_PORTABLE_HELPER_RELEASE_KEYS}")
    string(LENGTH "${_chast_release_keys}" _chast_release_keys_length)
    math(EXPR _chast_release_keys_last "${_chast_release_keys_length} - 1")
    string(SUBSTRING "${_chast_release_keys}" ${_chast_release_keys_last} 1
           _chast_release_keys_last_character)
    string(FIND "${_chast_release_keys}" ",," _chast_release_double_comma)
    if(_chast_release_keys_length EQUAL 0 OR
       _chast_release_keys_last_character STREQUAL "," OR
       NOT _chast_release_double_comma EQUAL -1)
        message(FATAL_ERROR
            "CHAST_PORTABLE_HELPER_RELEASE_KEYS contains an empty entry")
    endif()
    string(REPLACE "," ";" _chast_release_key_list "${_chast_release_keys}")
    list(LENGTH _chast_release_key_list _chast_release_key_count)
    if(_chast_release_key_count GREATER 8)
        message(FATAL_ERROR
            "CHAST_PORTABLE_HELPER_RELEASE_KEYS may pin at most eight keys")
    endif()
    set(_chast_release_key_ids "")
    set(_chast_release_key_publics "")
    foreach(_chast_release_entry ${_chast_release_key_list})
        string(LENGTH "${_chast_release_entry}" _chast_release_entry_length)
        if(NOT _chast_release_entry_length EQUAL 60 OR
           NOT _chast_release_entry MATCHES "^[0-9a-f]+:[A-Za-z0-9_-]+$")
            message(FATAL_ERROR
                "CHAST_PORTABLE_HELPER_RELEASE_KEYS entries must be key_id:public_key with a 16-character lowercase key id and a 43-character unpadded base64url public key")
        endif()
        string(SUBSTRING "${_chast_release_entry}" 0 16
               _chast_release_key_id)
        string(SUBSTRING "${_chast_release_entry}" 17 -1
               _chast_release_public_key)
        if(_chast_release_key_id IN_LIST _chast_release_key_ids)
            message(FATAL_ERROR
                "CHAST_PORTABLE_HELPER_RELEASE_KEYS repeats key id ${_chast_release_key_id}")
        endif()
        if(_chast_release_public_key IN_LIST _chast_release_key_publics)
            message(FATAL_ERROR
                "CHAST_PORTABLE_HELPER_RELEASE_KEYS repeats a public key")
        endif()
        list(APPEND _chast_release_key_ids "${_chast_release_key_id}")
        list(APPEND _chast_release_key_publics "${_chast_release_public_key}")
    endforeach()
    if(CHAST_PORTABLE_HELPER_RELEASE_PUBKEY)
        if(CHAST_PORTABLE_HELPER_RELEASE_KEY_ID IN_LIST _chast_release_key_ids OR
           CHAST_PORTABLE_HELPER_RELEASE_PUBKEY IN_LIST _chast_release_key_publics)
            message(FATAL_ERROR
                "the legacy release pin duplicates an entry in CHAST_PORTABLE_HELPER_RELEASE_KEYS")
        endif()
    endif()
    set(_chast_release_keys_value "${_chast_release_keys}")
endif()
string(LENGTH "${CHAST_PORTABLE_HELPER_RELEASE_NAME}"
       _chast_release_name_length)
if(_chast_release_name_length GREATER 128 OR
   NOT CHAST_PORTABLE_HELPER_RELEASE_NAME MATCHES "^[A-Za-z0-9][A-Za-z0-9._-]*$" OR
   CHAST_PORTABLE_HELPER_RELEASE_NAME STREQUAL "." OR
   CHAST_PORTABLE_HELPER_RELEASE_NAME STREQUAL "..")
    message(FATAL_ERROR
        "CHAST_PORTABLE_HELPER_RELEASE_NAME must be a single portable file name")
endif()

# Intel oneVPL. The static dispatcher is linked directly (VPL_SHARED=OFF is the
# config file's default, which is what D:/vpl_install_static ships); the
# runtime (libvpl.dll + the Intel driver's libmfxhw64.dll) is loaded by it at
# MFXLoad time. Point VPL_ROOT at the install when find_package cannot see it.
if(NOT DEFINED VPL_ROOT AND EXISTS "D:/vpl_install_static/lib/cmake/VPL")
    set(VPL_ROOT "D:/vpl_install_static" CACHE PATH "Intel oneVPL install prefix")
endif()
set(VPL_SHARED OFF CACHE BOOL "Use the shared instead of static oneVPL dispatcher")
find_package(VPL REQUIRED COMPONENTS dispatcher)

# Keep PDBs out of the source tree and give every target the same warning set.
add_compile_options(/W4 /permissive- /EHsc /utf-8 /Zc:preprocessor)

# Status text and the retry policy, shared by every layer. The COM helpers stay
# in chast.dxgi so the audio codec can format an Error without the capture
# stack.
add_library(chast.base STATIC
    src/win/error.cc)
target_include_directories(chast.base PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

# PNG encoding/decoding shared by screenshots and the clipboard image path.
# WIC keeps this independent of the capture stack so clipboard-only binaries do
# not pull in D3D11 just to convert a large DIB.
add_library(chast.png STATIC
    src/win/png_writer.cc)
target_include_directories(chast.png PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(chast.png PUBLIC chast.base ole32 windowscodecs)

# Password hashing, TOTP, DPAPI protection and the viewer's device key. CNG
# supplies PBKDF2/HMAC/ECDSA, crypt32 the data-protection API; neither has a
# dependency on the capture or network stacks.
add_library(chast.security STATIC
    src/security/security.cc
    src/win/user_context.cc)
target_include_directories(chast.security PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(chast.security PUBLIC chast.base bcrypt crypt32)

add_library(chast.dxgi STATIC
    src/win/com.cc
    src/capture/display.cc
    src/capture/rotation.cc
    src/capture/shader.cc
    src/capture/hdr_pass.cc
    src/capture/rotation_pass.cc
    src/capture/nv12_pass.cc
    src/capture/cursor.cc
    src/capture/dxgi_capturer.cc
    src/capture/gdi_capturer.cc
    src/capture/shared_capturer.cc
    src/capture/merged_capturer.cc)

target_include_directories(chast.dxgi PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(chast.dxgi PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

# d3dcompiler is delay-loaded: shader compilation is the only thing that needs
# it, and the HDR pass is gated on D3DCompile being present at runtime, so a
# system without the DLL falls back instead of failing to load.
target_link_libraries(chast.dxgi PUBLIC
    chast.base
    chast.png
    d3d11
    dxgi
    shcore
    advapi32
    user32
    gdi32
    ole32
    windowscodecs
    delayimp
    d3dcompiler)

target_link_options(chast.dxgi PUBLIC "/DELAYLOAD:d3dcompiler_47.dll")

# Standalone Opus from vcpkg. FFmpeg's static build also registers an Opus
# decoder, so its registry still needs these symbols, but chast calls
# opus_encode/opus_decode itself through Opus::opus instead of the libopus
# wrapper inside FFmpeg.
if(NOT DEFINED OPUS_ROOT AND EXISTS "D:/vcpkg/installed/x64-windows-static/share/opus")
    set(OPUS_ROOT "D:/vcpkg/installed/x64-windows-static" CACHE PATH "Opus install prefix")
endif()
if(DEFINED OPUS_ROOT)
    list(APPEND CMAKE_PREFIX_PATH "${OPUS_ROOT}")
endif()
find_package(Opus CONFIG REQUIRED)

# Zstandard for the v66 compressed CFIL block format. The static triplet
# matches Opus, so the library is linked in and no DLL ships beside the host
# or the viewer.
if(NOT DEFINED ZSTD_ROOT AND EXISTS "D:/vcpkg/installed/x64-windows-static/share/zstd")
    set(ZSTD_ROOT "D:/vcpkg/installed/x64-windows-static" CACHE PATH "zstd install prefix")
endif()
if(DEFINED ZSTD_ROOT)
    list(APPEND CMAKE_PREFIX_PATH "${ZSTD_ROOT}")
endif()
find_package(zstd CONFIG REQUIRED)

# VP9 software encoding/decoding and direct full-chroma pixel conversion.
if(NOT DEFINED VPX_ROOT AND EXISTS "D:/vcpkg/installed/x64-windows-static-md/include/vpx/vpx_codec.h")
    set(VPX_ROOT "D:/vcpkg/installed/x64-windows-static-md" CACHE PATH "libvpx and libyuv install prefix")
endif()
if(DEFINED VPX_ROOT)
    list(PREPEND CMAKE_PREFIX_PATH "${VPX_ROOT}")
endif()
find_package(unofficial-libvpx CONFIG REQUIRED)
find_package(libyuv CONFIG REQUIRED)
set_target_properties(unofficial::libvpx::libvpx yuv PROPERTIES MAP_IMPORTED_CONFIG_PROFILE Release)

# Ed25519 verification for v62 access tickets. vcpkg's static OpenSSL build
# supplies libcrypto; hosts pin the issuer public keys out of band, so the
# ticket signature never depends on the deployment host or link keys.
if(NOT DEFINED OPENSSL_ROOT_DIR AND EXISTS "D:/vcpkg/installed/x64-windows-static-md/lib/libcrypto.lib")
    set(OPENSSL_ROOT_DIR "D:/vcpkg/installed/x64-windows-static-md" CACHE PATH "OpenSSL install prefix")
endif()
set(OPENSSL_USE_STATIC_LIBS TRUE)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)

# Access-ticket v1 encoding and Ed25519 proofs. The host verifies tickets and
# the viewer signs possession proofs, so this sits below both products: it has
# no Windows dependencies beyond libcrypto, and neither side duplicates the
# byte format.
add_library(chast.access STATIC src/host/access_ticket.cc)
target_include_directories(chast.access PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(chast.access PUBLIC OpenSSL::Crypto)

# FFmpeg static build for hardware decoding. D3D11VA lives in libavutil and
# libavcodec supplies the H.264/HEVC decoders; vcpkg's x64-windows-static
# triplet ships both, so the receiver needs no FFmpeg DLLs at run time.
if(NOT DEFINED FFMPEG_ROOT AND EXISTS "D:/vcpkg/installed/x64-windows-static/lib/avcodec.lib")
    set(FFMPEG_ROOT "D:/vcpkg/installed/x64-windows-static" CACHE PATH "FFmpeg static install prefix")
endif()
if(NOT DEFINED FFMPEG_ROOT OR NOT EXISTS "${FFMPEG_ROOT}/lib/avcodec.lib")
    message(FATAL_ERROR "FFmpeg static libraries not found; set FFMPEG_ROOT to an install prefix with lib/avcodec.lib")
endif()
add_library(chast.ffmpeg STATIC src/codec/ffmpeg_compat.cc)
target_include_directories(chast.ffmpeg PUBLIC "${FFMPEG_ROOT}/include")
target_link_libraries(chast.ffmpeg PUBLIC
    "${FFMPEG_ROOT}/lib/avcodec.lib"
    "${FFMPEG_ROOT}/lib/avutil.lib"
    "${FFMPEG_ROOT}/lib/swresample.lib"
    # avcodec's codec registry pulls the Opus objects, which are the only
    # external codec in this static build.
    Opus::opus
    VPL::dispatcher
    mfuuid
    strmiids
    bcrypt)

# Hardware encoder. Kept out of chast.dxgi so the capture library has no
# dependency on the vendor runtime; it consumes what the capturer publishes.
# The decoder is FFmpeg D3D11VA; the oneVPL decoder is shelved in favour of it.
add_library(chast.codec STATIC
    src/codec/encoder_factory.cc
    src/codec/ffmpeg_encoder.cc
    src/codec/vpx_encoder.cc
    src/codec/vpx_decoder.cc
    src/codec/vpl_encoder.cc
    src/codec/ffmpeg_decoder.cc)

target_include_directories(chast.codec PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(chast.codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(chast.codec PRIVATE ONEVPL_EXPERIMENTAL)
target_link_libraries(chast.codec PUBLIC chast.dxgi VPL::dispatcher chast.ffmpeg
    unofficial::libvpx::libvpx yuv)

# Audio: Opus on the wire, WASAPI loopback capture and render (host) plus
# microphone capture (viewer). AAC-LC stays for older recordings and tests.
# Kept out of chast.codec so a build that only needs video does not link the
# audio endpoints; it has no capture-stack dependency beyond the headers
# protocol.h pulls in.
#
# SpeexDSP (BSD-3-Clause) supplies the echo canceller and preprocessor. vcpkg
# ships no CMake package for it, so the install prefix is located directly.
if(NOT DEFINED SPEEXDSP_ROOT AND EXISTS "D:/vcpkg/installed/x64-windows-static/include/speex/speex_echo.h")
    set(SPEEXDSP_ROOT "D:/vcpkg/installed/x64-windows-static" CACHE PATH "SpeexDSP install prefix")
endif()
if(NOT DEFINED SPEEXDSP_ROOT OR NOT EXISTS "${SPEEXDSP_ROOT}/include/speex/speex_echo.h")
    message(FATAL_ERROR "SpeexDSP not found; set SPEEXDSP_ROOT to an install prefix with include/speex and lib/speexdsp.lib")
endif()
add_library(SpeexDSP::speexdsp STATIC IMPORTED)
set_target_properties(SpeexDSP::speexdsp PROPERTIES
    IMPORTED_LOCATION "${SPEEXDSP_ROOT}/lib/speexdsp.lib"
    INTERFACE_INCLUDE_DIRECTORIES "${SPEEXDSP_ROOT}/include")

add_library(chast.audio STATIC
    src/audio/aac_codec.cc
    src/audio/opus_codec.cc
    src/audio/audio_dsp.cc
    src/audio/wasapi_capture.cc
    src/audio/wasapi_mic.cc
    src/audio/wasapi_player.cc)

target_include_directories(chast.audio PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(chast.audio PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(chast.audio PUBLIC chast.base chast.ffmpeg Opus::opus SpeexDSP::speexdsp ole32 propsys)

# MsQuic. The vcpkg install ships a config package under share/msquic; point
# MSQUIC_ROOT at the install prefix when find_package cannot see it.
if(NOT DEFINED MSQUIC_ROOT AND EXISTS "D:/vcpkg/installed/x64-windows/share/msquic")
    set(MSQUIC_ROOT "D:/vcpkg/installed/x64-windows" CACHE PATH "MsQuic install prefix")
endif()
if(DEFINED MSQUIC_ROOT)
    list(APPEND CMAKE_PREFIX_PATH "${MSQUIC_ROOT}")
endif()
find_package(msquic CONFIG REQUIRED)

# The Flutter Visual Studio generator adds a Profile configuration that
# neither the VPL package nor vcpkg's MsQuic exports. Map Profile onto the
# release binaries instead of modifying the installed packages.
if("Profile" IN_LIST CMAKE_CONFIGURATION_TYPES)
    foreach(_imported_target IN ITEMS VPL::dispatcher msquic)
        if(TARGET ${_imported_target})
            get_target_property(_release_location ${_imported_target} IMPORTED_LOCATION_RELEASE)
            if(_release_location)
                set_target_properties(${_imported_target} PROPERTIES
                    IMPORTED_LOCATION_PROFILE "${_release_location}")
            endif()
            get_target_property(_release_implib ${_imported_target} IMPORTED_IMPLIB_RELEASE)
            if(_release_implib)
                set_target_properties(${_imported_target} PROPERTIES
                    IMPORTED_IMPLIB_PROFILE "${_release_implib}")
            endif()
        endif()
    endforeach()
endif()

# Multi-format clipboard content, its CCLB container codec and the Win32
# clipboard backend. Shared by the host and the viewer; neither knows about
# capture or network.
add_library(chast.clipboard STATIC
    src/clipboard/clipboard.cc
    src/clipboard/clipboard_worker.cc
    src/clipboard/clipboard_staging.cc
    src/clipboard/clipboard_virtual.cc
    src/clipboard/clipboard_local.cc
    src/clipboard/clipboard_oledata.cc
    src/clipboard/clipboard_listener.cc
    src/clipboard/clipboard_win.cc)
target_include_directories(chast.clipboard PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(chast.clipboard PUBLIC chast.base chast.security chast.png user32 shell32 ole32 uuid shlwapi xmllite zstd::libzstd)

# Receive-side file handling: name sanitizing, resumable .part files, digest
# verification. The receiver side only; the viewer hashes what it sends through
# the same library.
add_library(chast.transfer STATIC
    src/clipboard/file_transfer.cc)
target_include_directories(chast.transfer PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(chast.transfer PUBLIC chast.base chast.security shell32 OpenSSL::Crypto)

# chast wire protocol, the MsQuic session and server-side input injection. No
# DXGI or VPL dependency, so the receiver side links this without the capture
# stack.
add_library(chast.net STATIC
    src/net/clipboard_channel.cc
    src/net/carrier.cc
    src/net/identity.cc
    src/net/port_forward_client.cc
    src/net/protocol.cc
    src/net/quic.cc
    src/win/desktop.cc
    src/win/input.cc)

target_include_directories(chast.net PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
# QuicAddrFromString() lives in msquic_winuser.h and calls ntdll's
# RtlIpv*StringToAddressEx, which the imported target does not declare.
# user32 supplies SendInput/GetSystemMetrics for the injector; wtsapi32 the
# session lock state behind the desktop tracker; shcore the per-monitor DPI
# declaration that keeps those APIs in physical pixels.
target_link_libraries(chast.net PUBLIC chast.base chast.security chast.clipboard msquic crypt32 ncrypt ws2_32 ntdll user32 wtsapi32 shcore imm32 zstd::libzstd)

# Host product code shared by the tray application and the command-line
# server: settings persistence and the capture/encode/serve loop. It sits on
# top of both chast.codec and chast.net so neither of those has to know about
# the other. Display mode changes share the host's durable driver state;
# read-only capture does not depend on that recovery stack.
add_library(chast.host STATIC
    src/capture/camera.cc
    src/capture/camera_capturer.cc
    src/capture/display_mode.cc
    src/host/audit_spool.cc
    src/host/camera_relay.cc
    src/host/display_privacy.cc
    src/host/desktop_stream.cc
    src/host/stream_recorder.cc
    src/host/recording_upload_queue.cc
    src/host/recording_disk.cc
    src/host/video_qos.cc
    src/host/shared_loopback.cc
    src/host/host_security.cc
    src/host/host_settings.cc
    src/host/machine_state_security.cc
    src/host/host_client_strategy.cc
    src/host/live_connection.cc
    src/host/control_cleanup_journal.cc
    src/host/control_cleanup_receipt.cc
    src/host/control_cleanup_production.cc
    src/host/control_cleanup_input.cc
    src/host/control_cleanup_power.cc
    src/host/control_cleanup_block_input.cc
    src/host/control_cleanup_wallpaper.cc
    src/host/control_cleanup_directory.cc
    src/host/control_cleanup_directory_borrow.cc
    src/host/control_cleanup_barrier.cc
    src/host/control_cleanup_receive.cc
    src/host/control_cleanup_receive_history.cc
    src/host/control_cleanup_recovery_lineage.cc
    src/host/control_cleanup_adjudication.cc
    src/host/control_cleanup_file_tree_recovery.cc
    src/host/control_cleanup_file_source_recovery.cc
    src/win/control_cleanup_file_adjudication.cc
    src/win/control_cleanup_producer_exit.cc
    src/host/control_cleanup_receive_recovery.cc
    src/host/control_cleanup_receive_verification.cc
    src/host/control_cleanup_receive_resume.cc
    src/host/control_cleanup_file_tree.cc
    src/win/directory_owner.cc
    src/host/control_cleanup_file.cc
    src/host/control_cleanup_file_access.cc
    src/host/control_cleanup_file_access_scope.cc
    src/host/control_cleanup_source.cc
    src/host/file_send_source.cc
    src/win/file_owner.cc
    src/win/file_access_owner.cc
    src/win/file_access_scope.cc
    src/win/observed_wallpaper.cc
    src/win/block_input.cc
    src/host/control_cleanup_admission.cc
    src/host/host_server.cc
    src/host/port_forward_relay.cc
    src/host/terminal_relay.cc
    src/host/virtual_display.cc
    src/win/annotation_history.cc
    src/win/annotation_overlay.cc
    src/win/annotation_paint.cc
    src/win/display_mode_guard.cc
    src/win/display_change_lease.cc
    src/win/display_topology_store.cc
    src/win/display_privacy.cc
    src/win/persistent_display_mode.cc
    src/win/display_recovery_identity.cc
    src/win/display_installer.cc
    src/win/display_driver_effect.cc
    src/win/display_driver_store.cc
    src/win/display_driver_lifecycle_store.cc
    src/win/machine_state_file_store.cc
    src/win/display_driver_compensation_session.cc
    src/win/display_driver_recovery_reservation.cc
    src/win/display_driver_compensation_guard.cc
    src/win/display_driver_adapter_restore.cc
    src/win/display_driver_layout_restore.cc
    src/win/display_driver_compensation_execute.cc
    src/win/display_driver_compensation_run.cc
    src/win/display_uninstall_topology.cc
    src/win/display_recovery_semantics.cc
    src/win/display_recovery_coordinator.cc
    src/win/display_recovery_coordinator_planner.cc
    src/win/display_recovery_coordinator_journal.cc
    src/win/display_recovery_coordinator_store.cc
    src/win/display_recovery_coordinator_approval.cc
    src/win/display_recovery_coordinator_verify.cc
    src/win/display_recovery_coordinator_execute.cc
    src/win/display_growth.cc
    src/win/virtual_display_probe.cc
    src/win/privacy.cc
    src/win/power_request.cc
    src/win/sas.cc
    src/win/show_cursor.cc
    src/win/cursor_hint_paint.cc
    src/win/wallpaper.cc)

target_include_directories(chast.host PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(chast.host PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_include_directories(chast.host PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tools)
# The Windows SDK OneCore import library supplies CompareObjectHandles for custody identity checks.
target_link_libraries(chast.host PUBLIC "${FFMPEG_ROOT}/lib/avformat.lib" secur32 OneCore)
# Media Foundation supplies camera enumeration and capture; mf holds the
# device-source helpers and mfuuid the format GUIDs. SetupAPI and CfgMgr
# identify virtual display adapters and their monitor children.
target_link_libraries(chast.host PUBLIC chast.codec chast.net chast.audio chast.clipboard chast.transfer chast.access shell32 ole32 mf mfplat mfreadwrite mfuuid setupapi cfgmgr32 advapi32 wintrust bcrypt winmm imm32 OpenSSL::Crypto crypt32 ws2_32)

# Windows integration shared by the tray and the service: firewall/autostart
# helpers, the Go tunnel child process and SCM control. Kept apart from
# chast.host so the command-line tools do not pull in Win32 process management
# just for the settings.
add_library(chast.host.tray STATIC
    host/i18n.cc
    host/i18n_en.cc
    host/platform.cc
    host/firewall_com_rule.cc
    host/firewall_transaction.cc
    host/file_snapshot.cc
    host/elevation_handoff.cc
    host/portable_helper_protocol.cc
    host/portable_helper_authorization.cc
    host/portable_helper_manager_channel.cc
    host/portable_helper_manager_task.cc
    host/portable_helper_input_journal.cc
    host/portable_helper_input_journal_store.cc
    host/portable_helper_input_cleanup.cc
    host/portable_helper_supervisor.cc
    host/portable_helper_win32_supervisor.cc
    host/portable_helper_service_channel.cc
    host/portable_helper_service_worker.cc
    host/portable_helper_worker_session.cc
    host/portable_helper_lifecycle.cc
    host/portable_helper_recovery.cc
    host/portable_helper_staging.cc
    host/portable_helper_approved_session.cc
    host/portable_helper_service.cc
    host/tunnel.cc
    host/service.cc
    host/service_control.cc
    host/service_manager_startup.cc
    host/windows_sessions.cc
    host/service_settings.cc
    host/service_log.cc)
target_include_directories(chast.host.tray PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/host)
target_compile_definitions(chast.host.tray PRIVATE
    CHAST_PORTABLE_HELPER_RELEASE_PUBKEY="${CHAST_PORTABLE_HELPER_RELEASE_PUBKEY}"
    CHAST_PORTABLE_HELPER_RELEASE_KEY_ID="${CHAST_PORTABLE_HELPER_RELEASE_KEY_ID}"
    CHAST_PORTABLE_HELPER_RELEASE_KEYS="${_chast_release_keys_value}"
    CHAST_PORTABLE_HELPER_RELEASE_NAME="${CHAST_PORTABLE_HELPER_RELEASE_NAME}")
target_link_libraries(chast.host.tray PUBLIC chast.host shell32 advapi32 wtsapi32 userenv oleaut32)

# Notification-area host application. It is product code, so it is built even
# when the test tools are switched off.
add_executable(chast-host WIN32 host/main.cc host/connections.cc host/service_manager.cc)
target_include_directories(chast-host PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(chast-host PRIVATE chast.host.tray comctl32 comdlg32)

# Crash-safe physical-display restoration helper. It receives only inherited
# kernel handles from the host and has no network or user configuration path.
add_executable(chast-display-guard host/display_guard_main.cc)
target_include_directories(chast-display-guard PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
                           ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(chast-display-guard PRIVATE chast.host)
add_dependencies(chast-host chast-display-guard)
add_custom_command(TARGET chast-display-guard POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:chast-display-guard> $<TARGET_FILE_DIR:chast-host>
    VERBATIM)
add_custom_command(TARGET chast-host POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:msquic> $<TARGET_FILE_DIR:chast-host>
    VERBATIM)

# The tray spawns the same Go agent the viewer uses. go build is incremental,
# so keeping the target on every build picks up agent changes without a
# reconfigure; the executable lands next to chast-host.exe.
find_program(GO_EXECUTABLE go)
if(GO_EXECUTABLE)
    set(CHAST_TUNNEL_OUT "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/chast-tunnel.exe")
    add_custom_target(chast_tunnel_binary ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>"
        COMMAND ${GO_EXECUTABLE} build -trimpath -o "${CHAST_TUNNEL_OUT}"
                ./cmd/chast-tunnel
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/server"
        BYPRODUCTS "${CHAST_TUNNEL_OUT}"
        COMMENT "Building chast-tunnel.exe"
        VERBATIM)
    add_dependencies(chast-host chast_tunnel_binary)
else()
    message(WARNING
        "Go was not found; the tray cannot register with a rendezvous service "
        "until chast-tunnel.exe is placed next to chast-host.exe.")
endif()

# Windows service host. The SCM entry point and the session worker share one
# executable: the service launches itself with --worker, so an upgrade only has
# to replace one file.
add_executable(chast-service host/service_main.cc host/worker.cc)
target_link_libraries(chast-service PRIVATE chast.host.tray)
add_dependencies(chast-service chast-display-guard)
add_custom_command(TARGET chast-service POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:msquic> $<TARGET_FILE_DIR:chast-service>
    VERBATIM)
if(GO_EXECUTABLE)
    add_dependencies(chast-service chast_tunnel_binary)
endif()

if(CHAST_BUILD_TESTS)
    target_compile_definitions(chast-host PRIVATE CHAST_NATIVE_ACCEPTANCE_FIXTURES)
    # Opt-in process acceptance uses the actual tray/tunnel executables and
    # separate files-only viewers. No desktop capture or UI automation.
    add_executable(chast-live-viewer-probe tools/live_viewer_probe.cc)
    target_link_libraries(chast-live-viewer-probe PRIVATE chast.host)
    add_custom_command(TARGET chast-live-viewer-probe POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:msquic> $<TARGET_FILE_DIR:chast-live-viewer-probe>
        VERBATIM)

    add_executable(chast-capture tools/capture.cc tools/crash_handler.cc)
    target_link_libraries(chast-capture PRIVATE chast.dxgi dbghelp)

    # Capture -> NV12 -> hardware or software encode -> elementary stream.
    add_executable(chast-encode tools/encode.cc tools/crash_handler.cc)
    target_link_libraries(chast-encode PRIVATE chast.codec dbghelp)

    add_executable(chast-dump tools/dump.cc tools/crash_handler.cc)
    target_link_libraries(chast-dump PRIVATE chast.dxgi dbghelp)

    # Opt-in debugger fault fixture, excluded from product builds and CTest.
    add_executable(chast-crash-fixture EXCLUDE_FROM_ALL tests/windows_crash_fixture.cc)

    # Elementary-stream decoder harness: proves the receiver's VPL path
    # without a network or a capture device.
    add_executable(chast-decode tools/decode.cc tools/crash_handler.cc)
    target_link_libraries(chast-decode PRIVATE chast.codec dbghelp)

    # Userspace weak-link relay for the QoS acceptance runs: a UDP hop with
    # delay, jitter, loss and a bandwidth bottleneck that the transport sees
    # as a real bad path. Independent of the chast libraries on purpose.
    add_executable(chast-netem tools/netem.cc)
    target_link_libraries(chast-netem PRIVATE ws2_32 winmm)

    # Capture -> encode -> QUIC -> decode. serve/connect run the two ends as
    # separate processes; verify closes the loop in one process and checks the
    # decoded content against an offline replay of the sent stream.
    add_executable(chast-quic tools/quic.cc tools/crash_handler.cc)
    # avformat is only needed for --record: the tool muxes the received stream
    # into an MP4 with the container writer, which the receive pipeline itself
    # never touches. Its TLS object resolves against SChannel.
    target_link_libraries(chast-quic PRIVATE chast.codec chast.net chast.host dbghelp
        "${FFMPEG_ROOT}/lib/avformat.lib" secur32)
    add_custom_command(TARGET chast-quic POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:msquic> $<TARGET_FILE_DIR:chast-quic>
        VERBATIM)

    # Headless viewer-engine acceptance: the Flutter shell only polls
    # ViewerStatus, so the real engine and a real HostServer run in one
    # process here to exercise the shared-folder walk over loopback QUIC.
    add_executable(chast-viewer-probe tools/viewer_probe.cc
        app/windows/viewer/viewer_engine.cc app/windows/viewer/display_video_receiver.cc)
    target_include_directories(chast-viewer-probe PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/app/windows/viewer
        ${CMAKE_CURRENT_SOURCE_DIR}/tools)
    target_compile_definitions(chast-viewer-probe PRIVATE NOMINMAX)
    # avformat only backs the engine's local recording, as in the runner.
    target_link_libraries(chast-viewer-probe PRIVATE chast.host d3d11 dxgi
        "${FFMPEG_ROOT}/lib/avformat.lib" secur32 imm32)
    add_custom_command(TARGET chast-viewer-probe POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:msquic> $<TARGET_FILE_DIR:chast-viewer-probe>
        VERBATIM)

    # Raw duplicate/acquire loop: isolates a driver or platform fault from the
    # capturer's own code when debugging.
    add_executable(chast-dup-loop tools/dup_loop.cc tools/crash_handler.cc)
    target_link_libraries(chast-dup-loop PRIVATE d3d11 dxgi dbghelp)

    # Pure-logic checks for the cursor helpers: no duplication, no GPU.
    add_executable(chast-cursor-test tests/cursor_test.cc)
    target_include_directories(chast-cursor-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(chast-cursor-test PRIVATE chast.dxgi)

    # Shared duplication readers on one output: independent GPU textures and
    # NV12 scales, detection of a shared rebuild, and survival while the
    # merged compositor or another reader comes and goes. Skips without a
    # capturable desktop.
    add_executable(chast-shared-capturer-test tests/shared_capturer_test.cc)
    target_link_libraries(chast-shared-capturer-test PRIVATE chast.dxgi)

    # GPU color and geometry stages against known textures: HDR scRGB ->
    # sRGB, video-processor rotation and the BGRA -> NV12 downscale. Runs on
    # the real adapter and skips stages the device cannot provide.
    add_executable(chast-capture-transform-test tests/capture_transform_test.cc)
    target_include_directories(chast-capture-transform-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(chast-capture-transform-test PRIVATE chast.dxgi)

    # PNG writing for screenshots: signature, decoded pixels and alpha forcing
    # through WIC. No GPU, no network.
    add_executable(chast-png-writer-test tests/png_writer_test.cc)
    target_link_libraries(chast-png-writer-test PRIVATE chast.png)

    # The viewer's sprite installer: validation, the scaled-handle cache and
    # release. Builds handles from a screen DC only, so it needs no desktop.
    add_executable(chast-remote-cursor-test tests/remote_cursor_test.cc
                   app/windows/viewer/remote_cursor.cc)
    target_include_directories(chast-remote-cursor-test
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/app/windows/viewer)
    target_link_libraries(chast-remote-cursor-test PRIVATE chast.dxgi)

    # The host counterpart of the sprite: the click ripple, the viewer colour
    # and label, and the premultiplied raster. Pure maths, no window.
    add_executable(chast-cursor-hint-test tests/cursor_hint_paint_test.cc
                   src/win/cursor_hint_paint.cc)
    target_include_directories(chast-cursor-hint-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

    # Freehand annotation raster: clipping, round caps and premultiplied BGRA.
    add_executable(chast-annotation-paint-test tests/annotation_paint_test.cc
                   src/win/annotation_history.cc
                   src/win/annotation_paint.cc)
    target_include_directories(chast-annotation-paint-test
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
                ${CMAKE_CURRENT_SOURCE_DIR}/include)

    # Pure-logic checks for the wire format and the HID -> scan-code table.
    add_executable(chast-protocol-test tests/protocol_test.cc)
    target_link_libraries(chast-protocol-test PRIVATE chast.net)

    add_executable(chast-keyboard-test tests/keyboard_test.cc
        app/windows/viewer/keyboard_capture.cc app/windows/viewer/local_text_input.cc)
    target_include_directories(chast-keyboard-test PRIVATE app/windows/viewer)
    target_link_libraries(chast-keyboard-test PRIVATE chast.net imm32)

    # Deterministic mutation coverage for every control parser, the stream
    # header decoders and the three reassembly parsers. Seeds are real maker
    # output; truncation, bit flips, insertions and random 1 MiB payloads must
    # only ever make a parser reject, never crash or over-allocate.
    add_executable(chast-protocol-fuzz-test tests/protocol_fuzz_test.cc)
    target_link_libraries(chast-protocol-fuzz-test PRIVATE chast.net)

    # The input-desktop tracker against the live session. Needs an interactive
    # desktop; the secure-desktop path cannot be produced from a test.
    add_executable(chast-desktop-test tests/desktop_test.cc)
    target_link_libraries(chast-desktop-test PRIVATE chast.net)

    # Cryptographic primitives against published vectors, plus a DPAPI and
    # device-key round trip in the user's own profile.
    add_executable(chast-security-test tests/security_test.cc)
    target_link_libraries(chast-security-test PRIVATE chast.security)

    # Settings file round-trip: no GPU, no network, no certificate store.
    add_executable(chast-host-settings-test tests/host_settings_test.cc)
    target_link_libraries(chast-host-settings-test PRIVATE chast.host.tray)
    add_executable(chast-recording-upload-queue-test
        tests/recording_upload_queue_test.cc)
    target_link_libraries(chast-recording-upload-queue-test PRIVATE chast.host)
    add_executable(chast-machine-state-security-test tests/machine_state_security_test.cc)
    target_include_directories(chast-machine-state-security-test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/host
        ${CMAKE_CURRENT_SOURCE_DIR}/host)
    target_link_libraries(chast-machine-state-security-test PRIVATE chast.host.tray)
    add_executable(chast-host-client-strategy-test tests/host_client_strategy_test.cc)
    target_link_libraries(chast-host-client-strategy-test PRIVATE chast.host)
    # Live connection control plane: runtime and connection id generation, the
    # snapshot file the agent signs, and the command/receipt state machine.
    # File-only, so it needs no GPU, network or interactive desktop.
    add_executable(chast-host-live-connection-test tests/host_live_connection_test.cc)
    target_link_libraries(chast-host-live-connection-test PRIVATE chast.host)
    # Immutable machine-store cleanup intent/result records. Uses protected
    # isolated files and synthetic effects; never changes desktop/devices.
    add_executable(chast-control-cleanup-journal-test tests/control_cleanup_journal_test.cc)
    target_link_libraries(chast-control-cleanup-journal-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-store-writer-test tests/control_cleanup_store_writer_test.cc)
    target_link_libraries(chast-control-cleanup-store-writer-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-history-test tests/control_cleanup_history_test.cc)
    target_link_libraries(chast-control-cleanup-history-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-receive-history-test tests/control_cleanup_receive_history_test.cc)
    target_link_libraries(chast-control-cleanup-receive-history-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-receive-recovery-test tests/control_cleanup_receive_recovery_test.cc)
    target_link_libraries(chast-control-cleanup-receive-recovery-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-input-test tests/control_cleanup_input_test.cc)
    target_link_libraries(chast-control-cleanup-input-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-power-test tests/control_cleanup_power_test.cc)
    target_link_libraries(chast-control-cleanup-power-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-block-input-test tests/control_cleanup_block_input_test.cc)
    target_link_libraries(chast-control-cleanup-block-input-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-wallpaper-test tests/control_cleanup_wallpaper_test.cc)
    target_link_libraries(chast-control-cleanup-wallpaper-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-directory-test tests/control_cleanup_directory_test.cc)
    target_link_libraries(chast-control-cleanup-directory-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-file-test tests/control_cleanup_file_test.cc)
    target_link_libraries(chast-control-cleanup-file-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-tree-test tests/control_cleanup_tree_test.cc)
    target_link_libraries(chast-control-cleanup-tree-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-staging-lifetime-test tests/control_cleanup_staging_lifetime_test.cc)
    target_link_libraries(chast-control-cleanup-staging-lifetime-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-receive-test tests/control_cleanup_receive_test.cc)
    target_link_libraries(chast-control-cleanup-receive-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-file-tree-test tests/control_cleanup_file_tree_test.cc)
    target_link_libraries(chast-control-cleanup-file-tree-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-sidecar-test tests/control_cleanup_sidecar_test.cc)
    target_link_libraries(chast-control-cleanup-sidecar-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-checkpoint-test tests/control_cleanup_checkpoint_test.cc)
    target_link_libraries(chast-control-cleanup-checkpoint-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-file-access-test tests/control_cleanup_file_access_test.cc)
    target_link_libraries(chast-control-cleanup-file-access-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-file-access-scope-test tests/control_cleanup_file_access_scope_test.cc)
    target_link_libraries(chast-control-cleanup-file-access-scope-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-source-test tests/control_cleanup_source_test.cc)
    target_link_libraries(chast-control-cleanup-source-test PRIVATE chast.host)
    add_executable(chast-control-cleanup-admission-test tests/control_cleanup_admission_test.cc)
    target_link_libraries(chast-control-cleanup-admission-test PRIVATE chast.host)

    # Process-wide session leases are tested with callbacks; the test never
    # creates a real Windows power request.
    add_executable(chast-reference-counted-lease-test
        tests/reference_counted_lease_test.cc)
    add_executable(chast-display-window-access-test tests/display_window_access_test.cc)
    add_executable(chast-session-tab-model-test tests/session_tab_model_test.cc)
    target_include_directories(chast-session-tab-model-test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/app/windows/runner)
    target_include_directories(chast-display-window-access-test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/app/windows/viewer)
    target_include_directories(chast-reference-counted-lease-test
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    if(WIN32)
        add_executable(chast-window-focus-test tests/window_focus_test.cc)
        target_include_directories(chast-window-focus-test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/app/windows/viewer)
        target_compile_features(chast-window-focus-test PRIVATE cxx_std_17)
        target_link_libraries(chast-window-focus-test PRIVATE user32)

        add_executable(chast-window-fullscreen-test tests/window_fullscreen_test.cc)
        target_include_directories(chast-window-fullscreen-test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/app/windows/runner)
        target_compile_features(chast-window-fullscreen-test PRIVATE cxx_std_17)
        target_link_libraries(chast-window-fullscreen-test PRIVATE user32)

        add_executable(chast-session-tab-visibility-test
            tests/session_tab_visibility_test.cc
            app/windows/runner/session_tab_visibility.cpp)
        target_include_directories(chast-session-tab-visibility-test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/app/windows/runner)
        target_compile_features(chast-session-tab-visibility-test PRIVATE cxx_std_17)
        target_link_libraries(chast-session-tab-visibility-test PRIVATE user32)

        # Exercises the real, short-lived Windows execution-state request.
        # The test never changes persistent power settings or starts a session.
        add_executable(chast-viewer-awake-request-test
            tests/viewer_awake_request_test.cc
            app/windows/viewer/viewer_awake_request.cc)
        target_include_directories(chast-viewer-awake-request-test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/include
            ${CMAKE_CURRENT_SOURCE_DIR}/app/windows/viewer)
        target_compile_definitions(chast-viewer-awake-request-test PRIVATE NOMINMAX)
        target_compile_features(chast-viewer-awake-request-test PRIVATE cxx_std_20)
        target_link_libraries(chast-viewer-awake-request-test PRIVATE PowrProf)
    endif()

    # JSONL records for the service and worker: timestamp shape, escaping,
    # invalid-UTF-8 replacement, rotation and concurrent appends.
    add_executable(chast-service-log-test tests/service_log_test.cc)
    target_link_libraries(chast-service-log-test PRIVATE chast.host.tray)

    # Hidden child-process exit and timeout handling; the test child is this
    # executable itself and never invokes netsh or SCM.
    add_executable(chast-platform-process-test tests/platform_process_test.cc)
    target_link_libraries(chast-platform-process-test PRIVATE chast.host.tray)

    # Pure ownership checks for fixed-name firewall rules; never accesses the
    # local firewall policy.
    add_executable(chast-firewall-rule-test tests/firewall_rule_test.cc)
    target_link_libraries(chast-firewall-rule-test PRIVATE chast.host.tray)
    add_executable(chast-firewall-transaction-test tests/firewall_transaction_test.cc)
    target_link_libraries(chast-firewall-transaction-test PRIVATE chast.host.tray)
    add_executable(chast-file-snapshot-test tests/file_snapshot_test.cc)
    target_link_libraries(chast-file-snapshot-test PRIVATE chast.host.tray)
    add_executable(chast-rollback-stack-test tests/rollback_stack_test.cc)
    target_link_libraries(chast-rollback-stack-test PRIVATE chast.host.tray)
    add_executable(chast-service-stop-test tests/service_stop_test.cc)
    target_include_directories(chast-service-stop-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/host)
    add_executable(chast-service-install-test tests/service_install_test.cc)
    target_include_directories(chast-service-install-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/host)
    add_executable(chast-service-uninstall-test tests/service_uninstall_test.cc)
    target_include_directories(chast-service-uninstall-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/host)
    add_executable(chast-portable-helper-lifecycle-test
        tests/portable_helper_lifecycle_test.cc)
    target_compile_definitions(chast-portable-helper-lifecycle-test PRIVATE
        CHAST_PORTABLE_HELPER_RELEASE_PINS_CONFIGURED=${_chast_release_pins_configured})
    target_link_libraries(chast-portable-helper-lifecycle-test PRIVATE chast.host.tray)

    # Multi-viewer host over loopback QUIC: concurrent admission, the
    # connection cap, per-session audit records and the control lease. The
    # concurrency cases use file-transfer sessions, so no GPU is needed; the
    # lease case skips itself when no interactive desktop exists.
    add_executable(chast-host-multi-test tests/host_multi_test.cc)
    target_link_libraries(chast-host-multi-test PRIVATE chast.host)
    add_executable(chast-host-parity-test tests/host_parity_test.cc)
    target_link_libraries(chast-host-parity-test PRIVATE chast.host.tray)
    add_executable(chast-desktop-stream-test tests/desktop_stream_test.cc)
    target_link_libraries(chast-desktop-stream-test PRIVATE chast.host)
    add_executable(chast-recording-disk-test tests/recording_disk_test.cc)
    target_link_libraries(chast-recording-disk-test PRIVATE chast.host)
    add_executable(chast-wallpaper-lease-test tests/wallpaper_lease_test.cc)
    target_link_libraries(chast-wallpaper-lease-test PRIVATE chast.host)
    # Shipping mode logic with an in-memory OS boundary; never changes displays.
    add_executable(chast-display-mode-test tests/display_mode_test.cc)
    target_include_directories(chast-display-mode-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_executable(chast-display-mode-guard-test tests/display_mode_guard_test.cc)
    target_include_directories(chast-display-mode-guard-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(chast-display-mode-guard-test PRIVATE chast.host)
    add_executable(chast-persistent-display-mode-test tests/persistent_display_mode_test.cc)
    target_include_directories(chast-persistent-display-mode-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(chast-persistent-display-mode-test PRIVATE chast.host)
    add_executable(chast-display-installer-test tests/display_installer_test.cc)
    target_include_directories(chast-display-installer-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    # This test includes the store implementation directly so its isolated
    # ProgramData override never enters the production chast.host library.
    target_compile_definitions(chast-display-installer-test PRIVATE CHAST_DISPLAY_DRIVER_TEST_ROOT=1)
    target_link_libraries(chast-display-installer-test PRIVATE chast.host)
    add_dependencies(chast-display-installer-test chast-display-guard)
    add_custom_command(TARGET chast-display-installer-test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:chast-display-guard> $<TARGET_FILE_DIR:chast-display-installer-test>
        VERBATIM)
    add_executable(chast-virtual-display-probe-test tests/virtual_display_probe_test.cc)
    target_include_directories(chast-virtual-display-probe-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(chast-virtual-display-probe-test PRIVATE chast.host)

    add_executable(chast-display-subscription-test tests/display_subscription_test.cc)
    target_link_libraries(chast-display-subscription-test PRIVATE chast.net chast.access)
    add_executable(chast-display-video-test tests/display_video_receiver_test.cc
        app/windows/viewer/display_video_receiver.cc app/windows/viewer/viewer_engine.cc)
    target_include_directories(chast-display-video-test PRIVATE tools)
    target_compile_definitions(chast-display-video-test PRIVATE NOMINMAX)
    target_link_libraries(chast-display-video-test PRIVATE chast.host d3d11 dxgi
        "${FFMPEG_ROOT}/lib/avformat.lib" secur32)
    add_executable(chast-video-qos-test tests/video_qos_test.cc src/host/video_qos.cc)
    target_include_directories(chast-video-qos-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

    # Host voice call: request/accept, Opus uplink and permission revocation
    # against a synthetic capture. Needs a desktop session, so it skips itself
    # when no interactive desktop exists.
    add_executable(chast-host-voice-test tests/host_voice_test.cc)
    target_link_libraries(chast-host-voice-test PRIVATE chast.host)

    # Host controls: lock, restart and block-input requests over loopback QUIC,
    # the permission and settings gates, the idempotent block toggle, and the
    # automatic release on revocation and session end. A synthetic backend
    # stands in for ExitWindowsEx/LockWorkStation/BlockInput. Needs a desktop
    # session, so it skips itself when no interactive desktop exists.
    add_executable(chast-host-control-test tests/host_control_test.cc)
    target_link_libraries(chast-host-control-test PRIVATE chast.host)

    add_executable(chast-clipboard-staging-test tests/clipboard_staging_test.cc)
    target_link_libraries(chast-clipboard-staging-test PRIVATE chast.net)

    add_executable(chast-clipboard-async-test tests/clipboard_async_test.cc
        app/windows/viewer/viewer_engine.cc app/windows/viewer/display_video_receiver.cc)
    target_include_directories(chast-clipboard-async-test PRIVATE app/windows/viewer tools)
    target_compile_definitions(chast-clipboard-async-test PRIVATE NOMINMAX)
    target_link_libraries(chast-clipboard-async-test PRIVATE chast.host d3d11 dxgi
        "${FFMPEG_ROOT}/lib/avformat.lib" secur32)
    add_custom_command(TARGET chast-clipboard-async-test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:msquic> $<TARGET_FILE_DIR:chast-clipboard-async-test>)

    # The shared clipboard listener: real WM_CLIPBOARDUPDATE on a private
    # window station, multiple subscribers, generation and unsubscribe. Skips
    # itself when the process cannot own a private window station.
    add_executable(chast-clipboard-listener-test tests/clipboard_listener_test.cc)
    target_link_libraries(chast-clipboard-listener-test PRIVATE chast.clipboard)
    # Real rich writer with a fake clipboard owner and failed allocations;
    # never reads or replaces the interactive user's clipboard.
    add_executable(chast-clipboard-write-test tests/clipboard_write_test.cc)
    target_link_libraries(chast-clipboard-write-test PRIVATE chast.net)
    add_executable(chast-clipboard-listener-startup-test tests/clipboard_listener_startup_test.cc)
    target_include_directories(chast-clipboard-listener-startup-test PRIVATE include)
    target_link_libraries(chast-clipboard-listener-startup-test PRIVATE user32)

    # OLE virtual file sources: descriptor parsing plus delayed reads from an
    # in-process IDataObject, including a source whose streams cannot seek.
    add_executable(chast-clipboard-oledata-test tests/clipboard_oledata_test.cc)
    target_compile_definitions(chast-clipboard-oledata-test PRIVATE NOMINMAX)
    target_link_libraries(chast-clipboard-oledata-test PRIVATE chast.net)
    add_custom_command(TARGET chast-clipboard-oledata-test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:msquic> $<TARGET_FILE_DIR:chast-clipboard-oledata-test>)

    # OS login: the password request over loopback QUIC, the permission and
    # logon-state gates, the exact text handed to a synthetic injector, and the
    # transport-level rejection of empty or multi-line passwords. Needs a
    # desktop session, so it skips itself when no interactive desktop exists.
    add_executable(chast-host-login-test tests/host_login_test.cc)
    target_link_libraries(chast-host-login-test PRIVATE chast.host)

    # Block input over the v38 host-action channel: the handshake consent, the
    # idempotent toggle and the automatic release when the input or block-input
    # permission is revoked. A synthetic backend stands in for BlockInput.
    # Needs a desktop session, so it skips itself when none exists.
    add_executable(chast-block-input-test tests/block_input_test.cc)
    target_link_libraries(chast-block-input-test PRIVATE chast.host)

    # Workstation lock after the last session: the settings switch, live
    # cancellation, a failing platform call and the shutdown exemption, in both
    # the single-viewer and the shared host. A synthetic backend stands in for
    # LockWorkStation. Needs a desktop session, so it skips itself when none
    # exists.
    add_executable(chast-lock-after-session-test tests/lock_after_session_test.cc)
    target_link_libraries(chast-lock-after-session-test PRIVATE chast.host)

    # Two desktop viewers on one shared host: view-only admission, the
    # follower's privacy and host-action refusals, focused chat and gesture
    # gating, and the remaining viewer continuing after the publisher leaves.
    # Needs a desktop session, so it skips itself when none exists.
    add_executable(chast-multi-session-test tests/multi_session_test.cc)
    target_link_libraries(chast-multi-session-test PRIVATE chast.host)

    # Explicit opt-in hardware acceptance for virtual display privacy and
    # management. Never registered with CTest: it disconnects physical outputs
    # temporarily and needs an installed driver.
    add_executable(chast-display-privacy-live tests/display_privacy_live.cc)
    target_include_directories(chast-display-privacy-live PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(chast-display-privacy-live PRIVATE chast.host)
    add_dependencies(chast-display-privacy-live chast-display-guard)

    # Virtual display detection, classification and mode choice. The live
    # probe is read-only and runs without a driver.
    add_executable(chast-virtual-display-test tests/virtual_display_test.cc)
    target_include_directories(chast-virtual-display-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(chast-virtual-display-test PRIVATE chast.host)

    # Display-privacy lifecycle boundaries and synthetic CCD topology, plus
    # the recovery lease the guard and the host share. No driver or network.
    add_executable(chast-display-privacy-test tests/display_privacy_test.cc)
    target_include_directories(chast-display-privacy-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(chast-display-privacy-test PRIVATE chast.host)

    # Shipping CCD restore logic against memory-only Win32 calls.
    add_executable(chast-display-topology-recovery-test tests/display_topology_recovery_test.cc)
    target_include_directories(chast-display-topology-recovery-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(chast-display-topology-recovery-test PRIVATE chast.host)

    add_executable(chast-display-topology-store-test tests/display_topology_store_test.cc)
    target_include_directories(chast-display-topology-store-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(chast-display-topology-store-test PRIVATE chast.host)

    # Remote monitor geometry and visibility recovery are tested without
    # changing the machine's display configuration.
    add_executable(chast-display-layout-test
        tests/display_layout_test.cc
        app/windows/runner/display_layout.cc)
    target_include_directories(chast-display-layout-test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/app/windows/runner)
    target_compile_definitions(chast-display-layout-test PRIVATE NOMINMAX)
    target_compile_features(chast-display-layout-test PRIVATE cxx_std_20)
    target_link_libraries(chast-display-layout-test PRIVATE shell32 ole32)

    # Authentication policy: modes, lockout, temporary password, 2FA,
    # trusted devices, allow list and permission intersection.
    add_executable(chast-host-security-test tests/host_security_test.cc)
    target_link_libraries(chast-host-security-test PRIVATE chast.host)

    # Access-ticket v1: the frozen golden vector, strict decoding, issuer and
    # host binding, the time window and the bounded replay cache. No network.
    add_executable(chast-access-ticket-test tests/access_ticket_test.cc)
    target_link_libraries(chast-access-ticket-test PRIVATE chast.host)

    # v62 managed admission over loopback QUIC: the host challenge, the Hello
    # ticket and possession proof, and the refusals for a missing ticket or a
    # foreign signing key. File-transfer sessions, so no GPU or desktop.
    add_executable(chast-managed-access-test tests/managed_access_test.cc)
    target_link_libraries(chast-managed-access-test PRIVATE chast.host)

    # v62 host session lease: a ticket-admitted file session is closed by the
    # host at the signed expiry, on the monotonic deadline, without traffic
    # extending it. Loopback HostServer, no GPU.
    add_executable(chast-host-ticket-lease-test tests/host_ticket_lease_test.cc)
    target_link_libraries(chast-host-ticket-lease-test PRIVATE chast.host)

    # AAC encode/decode round trip: no device, no network.
    add_executable(chast-audio-codec-test tests/audio_codec_test.cc)
    target_include_directories(chast-audio-codec-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_executable(chast-audio-forwarder-test tests/audio_forwarder_test.cc)
    target_include_directories(chast-audio-forwarder-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(chast-audio-forwarder-test PRIVATE chast.audio)
    target_link_libraries(chast-audio-codec-test PRIVATE chast.audio)

    # Echo cancellation and noise suppression against synthetic far/near
    # signals: no device, no network, deterministic.
    add_executable(chast-audio-dsp-test tests/audio_dsp_test.cc)
    target_link_libraries(chast-audio-dsp-test PRIVATE chast.audio)
    add_executable(chast-audio-capture-timing-test tests/audio_capture_timing_test.cc)
    target_include_directories(chast-audio-capture-timing-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(chast-audio-capture-timing-test PRIVATE chast.audio)

    # Adaptive playout lead for arrival-anchored audio: windowed slack,
    # hysteresis, the raise ceiling and the give-back. No device.
    add_executable(chast-audio-playout-test tests/audio_playout_test.cc)
    target_link_libraries(chast-audio-playout-test PRIVATE chast.audio)

    # Host-wide loopback fan-out: short stalls keep their packets, queue
    # overflow and the 500 ms stale-age budget are counted separately.
    add_executable(chast-shared-loopback-test tests/shared_loopback_test.cc
        src/host/shared_loopback.cc)
    target_include_directories(chast-shared-loopback-test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(chast-shared-loopback-test PRIVATE chast.audio)

    # Receive-side file handling: name sanitizing, resumable .part files and
    # digest verification, all inside a temporary directory.
    add_executable(chast-file-transfer-test tests/file_transfer_test.cc)
    target_link_libraries(chast-file-transfer-test PRIVATE chast.transfer)

    # Tunnel event parsing, argument construction and child lifecycle. The
    # lifecycle case relaunches this executable as a fake agent.
    add_executable(chast-host-tunnel-test tests/host_tunnel_test.cc)
    target_link_libraries(chast-host-tunnel-test PRIVATE chast.host.tray)

    # Tray language selection: the environment override, the viewer's shared
    # ui.json and the English table. No window is created.
    add_executable(chast-host-i18n-test tests/host_i18n_test.cc)
    target_link_libraries(chast-host-i18n-test PRIVATE chast.host.tray)

    # Raw TCP and WebSocket carrier framing against a loopback UDP echo,
    # including the RFC 6455 handshake, bad frames and the connection limit.
    add_executable(chast-carrier-test tests/carrier_test.cc)
    target_link_libraries(chast-carrier-test PRIVATE chast.net)

    # FFmpeg's input-buffer contract: a network access unit has no
    # AV_INPUT_BUFFER_PADDING_SIZE tail, so the decoder must copy it into a
    # padded packet. The fixture sits flush against a PROTECT_NONE page, which
    # turns an overread into a crash instead of silent heap damage. The access
    # unit is deliberately truncated, so a decode error is expected.
    add_executable(chast-decoder-padding-test tests/decoder_padding_test.cc)
    target_link_libraries(chast-decoder-padding-test PRIVATE chast.codec)

    # The recording container: the viewer muxes the access units it received
    # into MP4 without re-encoding. Reopens the files with libavformat and
    # checks zero-based timing, the key-frame flags and the rollover after a
    # picture-size change.
    add_executable(chast-mp4-recorder-test tests/mp4_recorder_test.cc)
    target_include_directories(chast-mp4-recorder-test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tools)
    # The static avformat object files pull its TLS, socket and RTSP helpers
    # even though this test only uses the MP4 demuxer.
    target_link_libraries(chast-mp4-recorder-test PRIVATE chast.host
        "${FFMPEG_ROOT}/lib/avformat.lib" secur32 crypt32 ws2_32 bcrypt ncrypt)

    enable_testing()

    # Codex and service runners may expose an inherited %TEMP% that is readable
    # but not writable, and some fixtures use fixed names inside it. Keep the
    # whole CTest tree inside the build directory so child host/viewer processes
    # inherit a writable, isolated location.
    set(CHAST_TEST_TEMP "${CMAKE_CURRENT_BINARY_DIR}/test-env")
    file(MAKE_DIRECTORY "${CHAST_TEST_TEMP}")

    add_test(NAME cursor COMMAND chast-cursor-test)
    add_test(NAME shared_capture COMMAND chast-shared-capturer-test)
    add_test(NAME capture_transform COMMAND chast-capture-transform-test)
    add_test(NAME png_writer COMMAND chast-png-writer-test)
    add_test(NAME remote_cursor COMMAND chast-remote-cursor-test)
    add_test(NAME cursor_hint COMMAND chast-cursor-hint-test)
    add_test(NAME annotation_paint COMMAND chast-annotation-paint-test)
    add_test(NAME protocol COMMAND chast-protocol-test)
    add_test(NAME display_window_access COMMAND chast-display-window-access-test)
    add_test(NAME session_tab_model COMMAND chast-session-tab-model-test)
    if(WIN32)
        # The probe uses a private desktop without switching the input desktop,
        # so it tests focus ownership without activating a window for the user.
        add_test(NAME window_focus COMMAND chast-window-focus-test)
        add_test(NAME window_fullscreen COMMAND chast-window-fullscreen-test)
        set_tests_properties(window_fullscreen PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE)
        set_tests_properties(window_focus PROPERTIES SKIP_RETURN_CODE 77)
        add_test(NAME session_tab_visibility
            COMMAND chast-session-tab-visibility-test)
    endif()
    add_test(NAME keyboard COMMAND chast-keyboard-test)
    add_test(NAME protocol_fuzz COMMAND chast-protocol-fuzz-test)
    set_tests_properties(protocol_fuzz PROPERTIES TIMEOUT 300)
    add_test(NAME desktop COMMAND chast-desktop-test)
    add_test(NAME security COMMAND chast-security-test)
    add_test(NAME host_settings COMMAND chast-host-settings-test)
    add_test(NAME recording_upload_queue COMMAND chast-recording-upload-queue-test)
    add_test(NAME host_client_strategy COMMAND chast-host-client-strategy-test
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/host_client_strategy.json"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/viewer_client_strategy.json")
    add_test(NAME host_live_connection COMMAND chast-host-live-connection-test)
    set_tests_properties(host_live_connection PROPERTIES TIMEOUT 120)
    add_test(NAME reference_counted_lease
        COMMAND chast-reference-counted-lease-test)
    if(WIN32)
        add_test(NAME viewer_awake_request COMMAND chast-viewer-awake-request-test)
        set_tests_properties(viewer_awake_request PROPERTIES TIMEOUT 30)
    endif()
    add_test(NAME service_log COMMAND chast-service-log-test)
    add_test(NAME platform_process COMMAND chast-platform-process-test)
    add_test(NAME firewall_rule COMMAND chast-firewall-rule-test)
    add_test(NAME firewall_transaction COMMAND chast-firewall-transaction-test)
    add_test(NAME file_snapshot COMMAND chast-file-snapshot-test)
    add_test(NAME rollback_stack COMMAND chast-rollback-stack-test)
    add_test(NAME service_stop COMMAND chast-service-stop-test)
    add_test(NAME service_install COMMAND chast-service-install-test)
    add_test(NAME service_uninstall COMMAND chast-service-uninstall-test)
    add_test(NAME portable_helper_lifecycle
        COMMAND chast-portable-helper-lifecycle-test)
    add_test(NAME host_multi COMMAND chast-host-multi-test)
    set_tests_properties(host_multi PROPERTIES TIMEOUT 180)
    add_test(NAME host_parity COMMAND chast-host-parity-test)
    add_test(NAME portable_helper_authorization
        COMMAND chast-host-parity-test --portable-helper-authorization)
    add_test(NAME portable_helper_elevation
        COMMAND chast-host-parity-test --elevation)
    add_test(NAME portable_helper_manager_lifecycle
        COMMAND chast-host-parity-test --portable-helper-manager-lifecycle)
    set_tests_properties(portable_helper_elevation PROPERTIES TIMEOUT 180)
    add_test(NAME desktop_stream COMMAND chast-desktop-stream-test)
    add_test(NAME shared_capturer COMMAND chast-shared-capturer-test)
    set_tests_properties(shared_capturer PROPERTIES TIMEOUT 60)
    add_test(NAME recording_disk COMMAND chast-recording-disk-test)
    add_test(NAME wallpaper_lease COMMAND chast-wallpaper-lease-test)
    set_tests_properties(recording_disk PROPERTIES TIMEOUT 30)
    add_test(NAME host_display_mode_recovery COMMAND chast-host-parity-test --display-modes)
    add_test(NAME host_display_topology_recovery COMMAND chast-host-parity-test --topology-recovery)
    set_tests_properties(host_display_topology_recovery PROPERTIES TIMEOUT 90)
    set_tests_properties(host_display_mode_recovery PROPERTIES TIMEOUT 60)
    add_test(NAME display_mode COMMAND chast-display-mode-test)
    set_tests_properties(display_mode PROPERTIES TIMEOUT 10)
    add_test(NAME display_mode_guard COMMAND chast-display-mode-guard-test)
    set_tests_properties(display_mode_guard PROPERTIES TIMEOUT 60)
    add_test(NAME persistent_display_mode COMMAND chast-persistent-display-mode-test)
    set_tests_properties(persistent_display_mode PROPERTIES TIMEOUT 120)
    add_test(NAME display_installer COMMAND chast-display-installer-test)
    set_tests_properties(display_installer PROPERTIES TIMEOUT 120)
    add_test(NAME display_desktop_compensation COMMAND chast-display-installer-test --desktop-compensation-tests)
    set_tests_properties(display_desktop_compensation PROPERTIES TIMEOUT 120 RESOURCE_LOCK display_change_lease)
    add_test(NAME display_compensation_finalization COMMAND chast-display-installer-test --compensation-finalization-tests)
    set_tests_properties(display_compensation_finalization PROPERTIES TIMEOUT 60 RESOURCE_LOCK display_change_lease)
    add_test(NAME display_compensation_run COMMAND chast-display-installer-test --compensation-run-tests)
    set_tests_properties(display_compensation_run PROPERTIES TIMEOUT 90 RESOURCE_LOCK display_change_lease)
    add_test(NAME display_recovery_coordinator_plan COMMAND chast-display-installer-test --recovery-coordinator-plan-tests)
    set_tests_properties(display_recovery_coordinator_plan PROPERTIES TIMEOUT 30 RESOURCE_LOCK display_change_lease)
    add_test(NAME display_recovery_coordinator_planner COMMAND chast-display-installer-test --recovery-coordinator-planner-tests)
    set_tests_properties(display_recovery_coordinator_planner PROPERTIES TIMEOUT 45 RESOURCE_LOCK display_change_lease)
    add_test(NAME display_recovery_coordinator_verify COMMAND chast-display-installer-test --recovery-coordinator-verify-tests)
    set_tests_properties(display_recovery_coordinator_verify PROPERTIES TIMEOUT 45 RESOURCE_LOCK display_change_lease)
    add_test(NAME display_recovery_coordinator_execute COMMAND chast-display-installer-test --recovery-coordinator-execute-tests)
    set_tests_properties(display_recovery_coordinator_execute PROPERTIES TIMEOUT 60 RESOURCE_LOCK display_change_lease)
    add_test(NAME display_recovery_coordinator_helper_handoff COMMAND chast-display-installer-test --recovery-coordinator-helper-handoff-tests)
    set_tests_properties(display_recovery_coordinator_helper_handoff PROPERTIES TIMEOUT 30 RESOURCE_LOCK display_change_lease SKIP_RETURN_CODE 77)
    add_test(NAME display_recovery_coordinator_mode_handoff COMMAND chast-display-installer-test --recovery-coordinator-mode-handoff-tests)
    set_tests_properties(display_recovery_coordinator_mode_handoff PROPERTIES TIMEOUT 30 RESOURCE_LOCK display_change_lease SKIP_RETURN_CODE 77)
    add_test(NAME display_recovery_coordinator_job_close COMMAND chast-display-installer-test --recovery-coordinator-job-close-tests)
    set_tests_properties(display_recovery_coordinator_job_close PROPERTIES TIMEOUT 30 RESOURCE_LOCK display_change_lease)
    add_test(NAME display_recovery_coordinator_helper_timeout COMMAND chast-display-installer-test --recovery-coordinator-helper-timeout-tests)
    set_tests_properties(display_recovery_coordinator_helper_timeout PROPERTIES TIMEOUT 30 RESOURCE_LOCK display_change_lease)
    add_test(NAME display_recovery_coordinator_crash_takeover COMMAND chast-display-installer-test --recovery-coordinator-crash-takeover-tests)
    set_tests_properties(display_recovery_coordinator_crash_takeover PROPERTIES TIMEOUT 60 RESOURCE_LOCK display_change_lease)
    add_test(NAME display_recovery_coordinator_journal COMMAND chast-display-installer-test --recovery-coordinator-journal-tests)
    set_tests_properties(display_recovery_coordinator_journal PROPERTIES TIMEOUT 30 RESOURCE_LOCK display_change_lease)
    add_test(NAME display_recovery_coordinator_store COMMAND chast-display-installer-test --recovery-coordinator-store-tests)
    set_tests_properties(display_recovery_coordinator_store PROPERTIES TIMEOUT 30 RESOURCE_LOCK display_change_lease)
    add_test(NAME display_recovery_coordinator_approval COMMAND chast-display-installer-test --recovery-coordinator-approval-tests)
    set_tests_properties(display_recovery_coordinator_approval PROPERTIES TIMEOUT 30 RESOURCE_LOCK display_change_lease)
    add_test(NAME virtual_display_probe COMMAND chast-virtual-display-probe-test)
    set_tests_properties(virtual_display_probe PROPERTIES TIMEOUT 15)
    add_test(NAME display_subscriptions COMMAND chast-display-subscription-test)
    add_test(NAME display_video COMMAND chast-display-video-test)
    add_test(NAME viewer_display_streams COMMAND chast-display-video-test --engine)
    add_test(NAME viewer_display_switch_replies COMMAND chast-display-video-test --switch-replies)
    set_tests_properties(viewer_display_switch_replies PROPERTIES TIMEOUT 30)
    foreach(control_kind IN ITEMS list mode follow topology recovery)
        add_test(NAME viewer_display_${control_kind}_replies
            COMMAND chast-display-video-test --control-replies ${control_kind})
        set_tests_properties(viewer_display_${control_kind}_replies PROPERTIES TIMEOUT 30)
    endforeach()
    set_tests_properties(viewer_display_streams PROPERTIES TIMEOUT 60)
    set_tests_properties(display_video PROPERTIES TIMEOUT 30)
    set_tests_properties(display_subscriptions PROPERTIES TIMEOUT 30)
    add_test(NAME video_qos COMMAND chast-video-qos-test)
    set_tests_properties(desktop_stream PROPERTIES TIMEOUT 45)
    # The production host parity suite covers several real loopback sessions
    # plus helper, display recovery and failure paths. Keep enough headroom for
    # the expanded suite to finish under CPU contention in the full CTest batch.
    set_tests_properties(host_parity PROPERTIES TIMEOUT 480)
    add_test(NAME host_voice COMMAND chast-host-voice-test)
    set_tests_properties(host_voice PROPERTIES TIMEOUT 180)
    add_test(NAME host_control COMMAND chast-host-control-test)
    set_tests_properties(host_control PROPERTIES TIMEOUT 180)
    add_test(NAME clipboard_staging COMMAND chast-clipboard-staging-test)
    add_test(NAME control_cleanup_journal COMMAND chast-control-cleanup-journal-test)
    set_tests_properties(control_cleanup_journal PROPERTIES TIMEOUT 45)
    add_test(NAME control_cleanup_store_writer COMMAND chast-control-cleanup-store-writer-test)
    set_tests_properties(control_cleanup_store_writer PROPERTIES TIMEOUT 60)
    add_test(NAME control_cleanup_history COMMAND chast-control-cleanup-history-test)
    set_tests_properties(control_cleanup_history PROPERTIES TIMEOUT 90)
    add_test(NAME control_cleanup_store_history COMMAND chast-control-cleanup-history-test --store-history-tests)
    set_tests_properties(control_cleanup_store_history PROPERTIES TIMEOUT 90)
    add_test(NAME control_cleanup_receive_history COMMAND chast-control-cleanup-receive-history-test)
    set_tests_properties(control_cleanup_receive_history PROPERTIES TIMEOUT 120)
    add_test(NAME control_cleanup_receive_recovery COMMAND chast-control-cleanup-receive-recovery-test)
    set_tests_properties(control_cleanup_receive_recovery PROPERTIES TIMEOUT 120)
    add_test(NAME control_cleanup_receive_resume COMMAND chast-control-cleanup-receive-recovery-test --resume-tests)
    set_tests_properties(control_cleanup_receive_resume PROPERTIES TIMEOUT 180)
    add_test(NAME control_cleanup_receive_publication COMMAND chast-control-cleanup-receive-recovery-test --publication-tests)
    set_tests_properties(control_cleanup_receive_publication PROPERTIES TIMEOUT 180)
    add_test(NAME control_cleanup_receive_host COMMAND chast-control-cleanup-receive-recovery-test --host-resume-tests)
    set_tests_properties(control_cleanup_receive_host PROPERTIES TIMEOUT 180)
    add_test(NAME control_cleanup_receive_resume_history COMMAND chast-control-cleanup-receive-recovery-test --resume-history-tests)
    set_tests_properties(control_cleanup_receive_resume_history PROPERTIES TIMEOUT 180)
    add_test(NAME control_cleanup_receive_restart COMMAND chast-control-cleanup-receive-recovery-test --restart-tests)
    set_tests_properties(control_cleanup_receive_restart PROPERTIES TIMEOUT 240)
    add_test(NAME control_cleanup_recovery_lineage COMMAND chast-control-cleanup-receive-recovery-test --lineage-tests)
    set_tests_properties(control_cleanup_recovery_lineage PROPERTIES TIMEOUT 180)
    add_test(NAME control_cleanup_adjudication COMMAND chast-control-cleanup-receive-recovery-test --adjudication-tests)
    set_tests_properties(control_cleanup_adjudication PROPERTIES TIMEOUT 180)
    add_test(NAME control_cleanup_file_adjudication COMMAND chast-control-cleanup-receive-recovery-test --file-adjudication-tests)
    set_tests_properties(control_cleanup_file_adjudication PROPERTIES TIMEOUT 180)
    add_test(NAME control_cleanup_input COMMAND chast-control-cleanup-input-test)
    set_tests_properties(control_cleanup_input PROPERTIES TIMEOUT 45)
    add_test(NAME control_cleanup_power COMMAND chast-control-cleanup-power-test)
    set_tests_properties(control_cleanup_power PROPERTIES TIMEOUT 45)
    add_test(NAME control_cleanup_block_input COMMAND chast-control-cleanup-block-input-test)
    set_tests_properties(control_cleanup_block_input PROPERTIES TIMEOUT 45)
    add_test(NAME control_cleanup_wallpaper COMMAND chast-control-cleanup-wallpaper-test)
    set_tests_properties(control_cleanup_wallpaper PROPERTIES TIMEOUT 45)
    add_test(NAME control_cleanup_directory COMMAND chast-control-cleanup-directory-test)
    set_tests_properties(control_cleanup_directory PROPERTIES TIMEOUT 45)
    add_test(NAME control_cleanup_file COMMAND chast-control-cleanup-file-test)
    set_tests_properties(control_cleanup_file PROPERTIES TIMEOUT 60)
    add_test(NAME control_cleanup_tree COMMAND chast-control-cleanup-tree-test)
    set_tests_properties(control_cleanup_tree PROPERTIES TIMEOUT 90)
    add_test(NAME control_cleanup_staging_lifetime COMMAND chast-control-cleanup-staging-lifetime-test)
    set_tests_properties(control_cleanup_staging_lifetime PROPERTIES TIMEOUT 90)
    add_test(NAME control_cleanup_receive COMMAND chast-control-cleanup-receive-test)
    set_tests_properties(control_cleanup_receive PROPERTIES TIMEOUT 180)
    add_test(NAME control_cleanup_file_tree COMMAND chast-control-cleanup-file-tree-test)
    set_tests_properties(control_cleanup_file_tree PROPERTIES TIMEOUT 180)
    add_test(NAME control_cleanup_sidecar COMMAND chast-control-cleanup-sidecar-test)
    set_tests_properties(control_cleanup_sidecar PROPERTIES TIMEOUT 180)
    add_test(NAME control_cleanup_checkpoint COMMAND chast-control-cleanup-checkpoint-test)
    set_tests_properties(control_cleanup_checkpoint PROPERTIES TIMEOUT 240)
    add_test(NAME control_cleanup_file_access COMMAND chast-control-cleanup-file-access-test)
    set_tests_properties(control_cleanup_file_access PROPERTIES TIMEOUT 240)
    add_test(NAME control_cleanup_file_access_scope COMMAND chast-control-cleanup-file-access-scope-test)
    set_tests_properties(control_cleanup_file_access_scope PROPERTIES TIMEOUT 240)
    add_test(NAME control_cleanup_source COMMAND chast-control-cleanup-source-test)
    set_tests_properties(control_cleanup_source PROPERTIES TIMEOUT 240)
    add_test(NAME control_cleanup_source_host COMMAND chast-host-control-test --durable-source)
    set_tests_properties(control_cleanup_source_host PROPERTIES TIMEOUT 240)
    add_test(NAME control_cleanup_source_legacy_host COMMAND chast-host-control-test --file-source)
    set_tests_properties(control_cleanup_source_legacy_host PROPERTIES TIMEOUT 120)
    add_test(NAME control_cleanup_admission COMMAND chast-control-cleanup-admission-test)
    set_tests_properties(control_cleanup_admission PROPERTIES TIMEOUT 60)
    add_test(NAME control_cleanup_host COMMAND chast-host-control-test --durable-admission)
    set_tests_properties(control_cleanup_host PROPERTIES TIMEOUT 90)
    add_test(NAME control_cleanup_clipboard_tree_host COMMAND chast-host-control-test --durable-clipboard-tree)
    set_tests_properties(control_cleanup_clipboard_tree_host PROPERTIES TIMEOUT 45)
    add_test(NAME control_cleanup_clipboard_virtual_host COMMAND chast-host-control-test --durable-clipboard-virtual)
    set_tests_properties(control_cleanup_clipboard_virtual_host PROPERTIES TIMEOUT 45)
    add_test(NAME control_cleanup_clipboard_ole_host COMMAND chast-host-control-test --durable-clipboard-ole)
    set_tests_properties(control_cleanup_clipboard_ole_host PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
    add_test(NAME control_cleanup_clipboard_staging_host COMMAND chast-host-control-test --durable-clipboard-staging)
    set_tests_properties(control_cleanup_clipboard_staging_host PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
    add_test(NAME control_cleanup_wallpaper_host COMMAND chast-host-control-test --durable-wallpaper)
    set_tests_properties(control_cleanup_wallpaper_host PROPERTIES TIMEOUT 90)
    set_tests_properties(clipboard_staging PROPERTIES TIMEOUT 45)
    add_test(NAME clipboard_async COMMAND chast-clipboard-async-test)
    set_tests_properties(clipboard_async PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
    add_test(NAME clipboard_listener COMMAND chast-clipboard-listener-test)
    set_tests_properties(clipboard_listener PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
    add_test(NAME clipboard_write COMMAND chast-clipboard-write-test)
    add_test(NAME clipboard_write_registration
        COMMAND chast-clipboard-write-test --registration-failure)
    set_tests_properties(clipboard_write clipboard_write_registration PROPERTIES TIMEOUT 10)
    add_test(NAME clipboard_listener_startup COMMAND chast-clipboard-listener-startup-test)
    set_tests_properties(clipboard_listener_startup PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)
    add_test(NAME clipboard_oledata COMMAND chast-clipboard-oledata-test)
    set_tests_properties(clipboard_oledata PROPERTIES TIMEOUT 60)
    add_test(NAME host_login COMMAND chast-host-login-test)
    set_tests_properties(host_login PROPERTIES TIMEOUT 180)
    add_test(NAME block_input COMMAND chast-block-input-test)
    set_tests_properties(block_input PROPERTIES TIMEOUT 180)
    add_test(NAME lock_after_session COMMAND chast-lock-after-session-test)
    set_tests_properties(lock_after_session PROPERTIES TIMEOUT 240)
    add_test(NAME multi_session COMMAND chast-multi-session-test)
    set_tests_properties(multi_session PROPERTIES TIMEOUT 180)
    add_test(NAME virtual_display COMMAND chast-virtual-display-test)
    add_test(NAME machine_state_security COMMAND chast-machine-state-security-test)
    set_tests_properties(machine_state_security PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
    add_test(NAME machine_state_security_untrusted_owner
        COMMAND chast-machine-state-security-test --untrusted-owner)
    set_tests_properties(machine_state_security_untrusted_owner PROPERTIES
        TIMEOUT 60 SKIP_RETURN_CODE 77)
    add_test(NAME display_privacy COMMAND chast-display-privacy-test)
    add_test(NAME display_topology_recovery COMMAND chast-display-topology-recovery-test)
    set_tests_properties(display_topology_recovery PROPERTIES TIMEOUT 90)
    add_test(NAME display_topology_store COMMAND chast-display-topology-store-test)
    set_tests_properties(display_topology_store PROPERTIES TIMEOUT 30)
    # These tests reserve the real coordination names, but never change OS displays.
    set_tests_properties(display_privacy virtual_display virtual_display_probe display_mode_guard display_topology_recovery persistent_display_mode display_installer
        PROPERTIES RESOURCE_LOCK display_change_lease)
    add_test(NAME display_layout COMMAND chast-display-layout-test)
    add_test(NAME host_security COMMAND chast-host-security-test)
    add_test(NAME access_ticket COMMAND chast-access-ticket-test)
    add_test(NAME managed_access COMMAND chast-managed-access-test)
    add_test(NAME host_ticket_lease COMMAND chast-host-ticket-lease-test)
    set_tests_properties(host_ticket_lease PROPERTIES TIMEOUT 120)
    add_test(NAME host_tunnel COMMAND chast-host-tunnel-test)
    add_test(NAME host_i18n COMMAND chast-host-i18n-test)
    add_test(NAME audio COMMAND chast-audio-codec-test)
    add_test(NAME audio_forwarder COMMAND chast-audio-forwarder-test)
    add_test(NAME audio_dsp COMMAND chast-audio-dsp-test)
    add_test(NAME audio_capture_timing COMMAND chast-audio-capture-timing-test)
    add_test(NAME audio_playout COMMAND chast-audio-playout-test)
    add_test(NAME shared_loopback COMMAND chast-shared-loopback-test)
    set_tests_properties(shared_loopback PROPERTIES TIMEOUT 10)
    add_test(NAME file_transfer COMMAND chast-file-transfer-test)
    add_test(NAME carrier COMMAND chast-carrier-test)
    add_test(NAME decoder_padding COMMAND chast-decoder-padding-test)
    # Raw-stream tooling must not guess Annex B framing for VP9.
    add_test(NAME decode_rejects_vp9
        COMMAND ${CMAKE_COMMAND}
                -DDECODE=$<TARGET_FILE:chast-decode>
                -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/tools/annexb.h
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/decode_rejects_vp9.cmake)
    add_test(NAME mp4_recorder COMMAND chast-mp4-recorder-test)

    add_test(NAME quic_microphone_reference COMMAND chast-quic --test-microphone-reference)
    set_tests_properties(quic_microphone_reference PROPERTIES TIMEOUT 10)

    # The weak-link frame-age allowance is derived from the degraded window,
    # the key-frame size and the link, so it is checked without a capture
    # device.
    add_test(NAME quic_weak_link_budget COMMAND chast-quic --test-weak-link-budget)
    set_tests_properties(quic_weak_link_budget PROPERTIES TIMEOUT 10)

    # Localhost loopback: needs an interactive desktop like the other capture
    # tools, so it is not part of the pure-logic set.
    add_test(NAME quic_loopback
        COMMAND chast-quic verify --port 45433 --seconds 4 --request-keyframe-ms 1200
                --file-upload --file-download --privacy --quiet)
    set_tests_properties(quic_loopback PROPERTIES TIMEOUT 120)
    # The preference probe switches codec families mid-session, so it runs on
    # its own port and the plain loopback above keeps the offline replay check.
    # Port forwarding: the host dials a real loopback TCP echo endpoint and the
    # viewer's bytes travel QUIC -> host -> TCP -> echo and back.
    add_test(NAME quic_port_forward
        COMMAND chast-quic verify --port 45503 --port-forward --quiet)
    set_tests_properties(quic_port_forward PROPERTIES TIMEOUT 120)
    add_test(NAME quic_port_forward_denied
        COMMAND chast-quic verify --port 45504 --port-forward-denied --quiet)
    set_tests_properties(quic_port_forward_denied PROPERTIES TIMEOUT 120)
    # The viewer-side listener: a real local TCP client reaches the host's TCP
    # endpoint through the viewer's 127.0.0.1 listener and the CPFW streams.
    add_test(NAME quic_port_forward_local
        COMMAND chast-quic verify --port 45505 --port-forward-local --quiet)
    set_tests_properties(quic_port_forward_local PROPERTIES TIMEOUT 120)
    # Remote terminal: the in-process host starts a real shell under ConPTY,
    # the viewer types into it, and the console's own output must come back
    # before the host reports a clean exit.
    add_test(NAME quic_terminal
        COMMAND chast-quic verify --port 45506 --terminal --quiet)
    set_tests_properties(quic_terminal PROPERTIES TIMEOUT 120)
    add_test(NAME quic_terminal_denied
        COMMAND chast-quic verify --port 45507 --terminal-denied --quiet)
    set_tests_properties(quic_terminal_denied PROPERTIES TIMEOUT 120)
    # Remote camera: the host enumerates its cameras, answers the list, and
    # when one exists opens it and must stream hardware-encoded access units
    # over CCAM before the viewer stops it. A host without a camera still
    # proves the list round-trip.
    add_test(NAME quic_camera
        COMMAND chast-quic verify --port 45508 --camera --quiet)
    set_tests_properties(quic_camera PROPERTIES TIMEOUT 180)
    add_test(NAME quic_camera_denied
        COMMAND chast-quic verify --port 45509 --camera-denied --quiet)
    set_tests_properties(quic_camera_denied PROPERTIES TIMEOUT 120)
    add_test(NAME quic_stream_options
        COMMAND chast-quic verify --port 45434 --stream-options --quiet)
    set_tests_properties(quic_stream_options PROPERTIES TIMEOUT 120)
    # Idle auto-disconnect: viewer input must keep the session alive across two
    # timeout windows (desktop and terminal input); shell output alone must
    # not reset the timer. A quiet session must be closed by the host, and a
    # host with the timeout off must leave it open. The probe overrides the
    # persisted minutes with a millisecond test value.
    add_test(NAME quic_idle_disconnect
        COMMAND chast-quic verify --port 45522 --idle-disconnect --quiet)
    set_tests_properties(quic_idle_disconnect PROPERTIES TIMEOUT 180)
    # Shared-folder browsing: the viewer lists the host's receive directory and
    # one subfolder, the sandbox refuses escapes, and a viewer-requested
    # download crosses CFIL and is compared with the seeded payload.
    add_test(NAME quic_file_browse
        COMMAND chast-quic verify --port 45510 --file-browse --quiet)
    set_tests_properties(quic_file_browse PROPERTIES TIMEOUT 120)
    # CFIL v2 compression: the host offers a 1 MiB compressible .txt and the
    # viewer must report a v2 block stream whose wire bytes stay far below the
    # file size while the decoded bytes still match the offered digest.
    add_test(NAME quic_file_compression
        COMMAND chast-quic verify --port 45512 --file-download --file-compression --quiet)
    set_tests_properties(quic_file_compression PROPERTIES TIMEOUT 120)
    # Recursive folder download and upload through the real ViewerEngine: the
    # walk must mirror the seeded tree including empty folders, a cancel must
    # end with code 2 and leave no partial file, and a dropped file plus a
    # dropped folder must land byte-for-byte under the browsed folder with the
    # host creating the nested directories. The remote console must open at
    # 80x24, echo a typed marker, accept a resize to 100x30 and close cleanly.
    # Downloads land in a per-run scratch directory under test-temp, never in
    # the user's Downloads folder, and the probe removes them again.
    add_test(NAME viewer_folder_download COMMAND chast-viewer-probe)
    set_tests_properties(viewer_folder_download PROPERTIES TIMEOUT 180)
    # Two independent viewer engines share one loopback host; their local
    # audio-processing choices and recordings must remain session-scoped.
    add_test(NAME viewer_session_isolation
        COMMAND chast-viewer-probe --viewer-session-isolation)
    set_tests_properties(viewer_session_isolation PROPERTIES TIMEOUT 120)
    # Memory-only audio factories exercise slow initialization and cancellation.
    add_test(NAME viewer_media_lifecycle COMMAND chast-viewer-probe --media-lifecycle)
    set_tests_properties(viewer_media_lifecycle PROPERTIES TIMEOUT 120)
    add_test(NAME viewer_media_device_updates COMMAND chast-viewer-probe --media-device-updates)
    set_tests_properties(viewer_media_device_updates PROPERTIES TIMEOUT 90)
    add_test(NAME viewer_audio_output_recovery COMMAND chast-viewer-probe --audio-output-recovery)
    set_tests_properties(viewer_audio_output_recovery PROPERTIES TIMEOUT 90)
    add_test(NAME viewer_voice_output COMMAND chast-viewer-probe --voice-output)
    set_tests_properties(viewer_voice_output PROPERTIES TIMEOUT 120)
    add_test(NAME viewer_playback_reference COMMAND chast-viewer-probe --playback-reference)
    set_tests_properties(viewer_playback_reference PROPERTIES TIMEOUT 120)
    add_test(NAME viewer_recording_revocation
        COMMAND chast-viewer-probe --viewer-recording-revocation)
    set_tests_properties(viewer_recording_revocation PROPERTIES TIMEOUT 120)
    # Two ViewerEngine sessions receive synthetic silent Opus through
    # in-memory players; opposite mute states, continued decode during mute,
    # slow 5 FPS video, sibling survival and reconnect are checked without
    # opening a physical audio output.
    add_test(NAME viewer_audio_video_isolation
        COMMAND chast-viewer-probe --audio-video-isolation)
    set_tests_properties(viewer_audio_video_isolation PROPERTIES TIMEOUT 120)
    # Protocol v32: a files-only request must reach streaming with no picture
    # size, no displays and zero frames, and the same shared folder must still
    # list, download and accept an upload. The refuser host (file transfer off)
    # must refuse the Hello with AccessDenial::Declined instead of streaming.
    add_test(NAME viewer_files_only COMMAND chast-viewer-probe --files-only)
    set_tests_properties(viewer_files_only PROPERTIES TIMEOUT 180)
    add_test(NAME viewer_files_only_denied COMMAND chast-viewer-probe --files-only-denied)
    set_tests_properties(viewer_files_only_denied PROPERTIES TIMEOUT 120)
    # Protocol v33 clipboard files: a host copy of a text file, a binary with
    # a non-ASCII name and a folder with a nested tree must reach the viewer
    # as one FileList, download through the ordinary transfer channel, and land
    # byte-for-byte in a staging folder the clipboard sink captures, with the
    # folder tree rebuilt from rel_path. The host clipboard is faked, the sink
    # stands in for CF_HDROP, and the staged copies are removed.
    add_test(NAME viewer_clipboard_files COMMAND chast-viewer-probe --clipboard-files)
    set_tests_properties(viewer_clipboard_files PROPERTIES TIMEOUT 120)
    # Protocol v34 reverse clipboard files: a viewer copy of the same shape is
    # announced as a FileList, uploaded through clipboard-marked offers and
    # staged by the host below one session temp folder with per-entry item
    # directories; the captured CF_HDROP must name the three top items with the
    # tree intact, nothing may echo back to the viewer, and the staging folder
    # must be gone once the session ends.
    add_test(NAME viewer_clipboard_files_up COMMAND chast-viewer-probe --clipboard-files-up)
    set_tests_properties(viewer_clipboard_files_up PROPERTIES TIMEOUT 120)
    # Protocol v69 file conflicts: an existing destination is never renamed
    # silently. The viewer prompts for both directions, Skip keeps the
    # existing file apart from failures, Overwrite replaces it, Cancel drops
    # the queue, and one remembered answer covers uploads and downloads.
    add_test(NAME viewer_file_conflict COMMAND chast-viewer-probe --file-conflict)
    set_tests_properties(viewer_file_conflict PROPERTIES TIMEOUT 180)
    # Protocol v74 directory offers: empty and nested folders are created without
    # being counted as sent files, zero-byte files remain files, and Windows
    # junctions are refused as roots and skipped inside ordinary trees.
    add_test(NAME viewer_directory_upload COMMAND chast-viewer-probe --directory-upload)
    set_tests_properties(viewer_directory_upload PROPERTIES TIMEOUT 180)
    # Native clipboard formats, including independent PNG/image-png handles,
    # oversized DIB conversion and a broken PNG falling back to a valid DIB.
    # The private window station may be prohibited by a runner's token policy;
    # that environment limitation is reported as skipped, never as a pass.
    add_test(NAME viewer_clipboard_native COMMAND chast-viewer-probe --clipboard-native)
    set_tests_properties(viewer_clipboard_native PROPERTIES
        TIMEOUT 60 SKIP_RETURN_CODE 77)
    # The FFmpeg backend serves the adapters oneVPL does not cover and is the
    # second attempt on Intel. Pin it to exercise its D3D11VA frame pool, rate
    # programming and replay path instead of Auto's oneVPL choice.
    add_test(NAME quic_loopback_ffmpeg
        COMMAND chast-quic verify --port 45463 --seconds 4 --request-keyframe-ms 1200
                --file-upload --file-download --privacy --encoder ffmpeg --quiet)
    set_tests_properties(quic_loopback_ffmpeg PROPERTIES TIMEOUT 120)
    add_test(NAME quic_stream_options_ffmpeg
        COMMAND chast-quic verify --port 45473 --stream-options --encoder ffmpeg --quiet)
    set_tests_properties(quic_stream_options_ffmpeg PROPERTIES TIMEOUT 120)
    # The merged view builds its canvas from every output, so its handshake,
    # union geometry and no-op merge switch get their own loopback.
    add_test(NAME quic_merged
        COMMAND chast-quic verify --port 45435 --merged --quiet)
    set_tests_properties(quic_merged PROPERTIES TIMEOUT 120)
    # The same loopback over each carrier: the host still terminates QUIC and
    # encodes video, while the viewer's datagrams travel inside TCP/WebSocket.
    add_test(NAME quic_carrier_tcp
        COMMAND chast-quic verify --port 45443 --transport tcp --quiet)
    set_tests_properties(quic_carrier_tcp PROPERTIES TIMEOUT 120)
    add_test(NAME quic_carrier_ws
        COMMAND chast-quic verify --port 45453 --transport ws --quiet)
    set_tests_properties(quic_carrier_ws PROPERTIES TIMEOUT 120)
    # Viewer-side recording: the probe muxes the received access units into an
    # MP4, reopens the files with the container demuxer and checks the sample
    # counts against what the session carried. verify's default 75% resolution
    # probe resizes the stream mid-session, so this run also exercises the
    # rollover into a second segment. Both files are removed afterwards unless
    # --save is also given.
    add_test(NAME quic_recording
        COMMAND chast-quic verify --port 45514 --seconds 4
                --record .chast-quic-record-test.mp4 --quiet)
    set_tests_properties(quic_recording PROPERTIES TIMEOUT 120)
    # The same recording probe with HEVC requested. Where the host cannot
    # encode HEVC (an Intel HD 630 falls back to H.264) the run still records
    # and verifies whatever codec the stream carried: the muxer describes each
    # segment from its own key frame and verify checks that description. On a
    # host with an HEVC encoder the same run exercises the hvcC path.
    add_test(NAME quic_recording_hevc
        COMMAND chast-quic verify --port 45511 --seconds 4
                --record .chast-quic-record-hevc-test.mp4 --codec hevc --quiet)
    set_tests_properties(quic_recording_hevc PROPERTIES TIMEOUT 120)
    # The documented weak-network acceptance as an automated loop: an
    # in-process relay sits between the viewer (--port) and the host
    # (--port + 1) and adds 80 ms + 20 ms jitter, 3% loss and a 1 Mbps
    # bottleneck for eight seconds, then goes clean. The 3 Mbps stream must
    # stay intact while the ABR cuts below the bottleneck and climbs back,
    # and every decision must re-announce the stream.
    add_test(NAME quic_weak_network
        COMMAND chast-quic verify --port 45513 --netem --quiet)
    set_tests_properties(quic_weak_network PROPERTIES TIMEOUT 180)

    # Apply the isolated temp root to every test registered above. <TEST_NAME>
    # is expanded by CTest per test, so parallel jobs never share the fixed
    # fixture names used by several host tests.
    get_property(CHAST_TESTS DIRECTORY PROPERTY TESTS)
    foreach(test_name IN LISTS CHAST_TESTS)
        set(test_temp "${CHAST_TEST_TEMP}/${test_name}")
        file(MAKE_DIRECTORY "${test_temp}")
        set_tests_properties("${test_name}" PROPERTIES
            ENVIRONMENT "TEMP=${test_temp};TMP=${test_temp}")
    endforeach()

    # Fail-closed allowlist: new CTests stay out of the reviewed safe batch
    # until their side effects have been audited explicitly.
    set(CHAST_REVIEWED_NONDESTRUCTIVE_TESTS
        control_cleanup_journal
        control_cleanup_store_writer
        control_cleanup_history
        control_cleanup_store_history
        control_cleanup_receive_history
        control_cleanup_receive_recovery
        control_cleanup_receive_resume
        control_cleanup_receive_publication
        control_cleanup_receive_host
        control_cleanup_receive_resume_history
        control_cleanup_receive_restart
        control_cleanup_recovery_lineage
        control_cleanup_adjudication
        control_cleanup_file_adjudication
        control_cleanup_input
        control_cleanup_power
        control_cleanup_block_input
        control_cleanup_wallpaper
        control_cleanup_directory
        control_cleanup_file
        control_cleanup_tree
        control_cleanup_staging_lifetime
        control_cleanup_receive
        control_cleanup_file_tree
        control_cleanup_sidecar
        control_cleanup_checkpoint
        control_cleanup_file_access
        control_cleanup_file_access_scope
        control_cleanup_source
        control_cleanup_source_host
        control_cleanup_source_legacy_host
        control_cleanup_admission
        control_cleanup_host
        control_cleanup_wallpaper_host
        control_cleanup_clipboard_ole_host
        control_cleanup_clipboard_staging_host
        cursor
        capture_transform
        png_writer
        remote_cursor
        cursor_hint
        annotation_paint
        protocol
        display_window_access
        session_tab_model
        window_focus
        session_tab_visibility
        keyboard
        protocol_fuzz
        desktop
        security
        host_settings
        recording_upload_queue
        host_client_strategy
        host_live_connection
        reference_counted_lease
        viewer_awake_request
        service_log
        platform_process
        firewall_rule
        firewall_transaction
        file_snapshot
        rollback_stack
        service_stop
        service_install
        service_uninstall
        portable_helper_authorization
        portable_helper_elevation
        portable_helper_manager_lifecycle
        portable_helper_lifecycle
        host_parity
        desktop_stream
        recording_disk
        wallpaper_lease
        host_display_mode_recovery
        host_display_topology_recovery
        display_mode
        display_mode_guard
        persistent_display_mode
        display_installer
        display_desktop_compensation
        display_compensation_finalization
        display_compensation_run
        display_recovery_coordinator_plan
        display_recovery_coordinator_journal
        display_recovery_coordinator_store
        display_recovery_coordinator_approval
        virtual_display_probe
        display_subscriptions
        display_video
        viewer_display_streams
        viewer_display_switch_replies
        viewer_display_list_replies
        viewer_display_mode_replies
        viewer_display_follow_replies
        viewer_display_topology_replies
        viewer_display_recovery_replies
        video_qos
        host_voice
        clipboard_listener
        clipboard_write
        clipboard_write_registration
        clipboard_listener_startup
        clipboard_oledata
        clipboard_staging
        lock_after_session
        virtual_display
        machine_state_security
        machine_state_security_untrusted_owner
        display_privacy
        display_topology_recovery
        display_topology_store
        display_layout
        host_security
        access_ticket
        managed_access
        host_ticket_lease
        host_tunnel
        host_i18n
        audio
        audio_forwarder
        audio_dsp
        audio_playout
        shared_loopback
        file_transfer
        carrier
        decoder_padding
        decode_rejects_vp9
        mp4_recorder
        quic_microphone_reference
        quic_weak_link_budget
        viewer_files_only
        viewer_files_only_denied
        viewer_clipboard_native
    )
    list(LENGTH CHAST_REVIEWED_NONDESTRUCTIVE_TESTS
         CHAST_REVIEWED_NONDESTRUCTIVE_TEST_COUNT)
    if(NOT CHAST_REVIEWED_NONDESTRUCTIVE_TEST_COUNT EQUAL 134)
        message(FATAL_ERROR
            "The reviewed non-destructive CTest allowlist must contain 134 tests")
    endif()
    foreach(test_name IN LISTS CHAST_REVIEWED_NONDESTRUCTIVE_TESTS)
        if(NOT test_name IN_LIST CHAST_TESTS)
            message(FATAL_ERROR
                "Reviewed non-destructive CTest '${test_name}' is not registered")
        endif()
    endforeach()
    set_tests_properties(${CHAST_REVIEWED_NONDESTRUCTIVE_TESTS}
        PROPERTIES LABELS "reviewed_non_destructive")
endif()
