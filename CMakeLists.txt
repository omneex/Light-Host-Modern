cmake_minimum_required(VERSION 3.22)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" LIGHTHOST_VERSION_TEXT)
if(NOT LIGHTHOST_VERSION_TEXT MATCHES "^((0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*))\n?$")
    message(FATAL_ERROR "VERSION must contain one stable X.Y.Z version.")
endif()
set(LIGHTHOST_VERSION "${CMAKE_MATCH_1}")
if(CMAKE_MATCH_2 GREATER 255 OR CMAKE_MATCH_3 GREATER 255 OR CMAKE_MATCH_4 GREATER 65535)
    message(FATAL_ERROR "VERSION exceeds Windows Installer limits (255.255.65535).")
endif()

project(LightHostModern VERSION "${LIGHTHOST_VERSION}" LANGUAGES C CXX)

set(LIGHTHOST_VERSION_WINDOWS "${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0")
configure_file(Source/LightHostVersion.h.in generated/LightHostVersion.h @ONLY)
include_directories("${CMAKE_CURRENT_BINARY_DIR}/generated")

if(NOT WIN32)
    message(FATAL_ERROR "LightHostModern is now maintained as a Windows-only application.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
option(LIGHTHOST_REALTIME_AUDIT "Instrument this host executable's callback allocations in Release validation builds" OFF)

include(FetchContent)
include(CTest)
if(BUILD_TESTING)
    set(LIGHTHOST_CATCH2_DIR "" CACHE PATH "Optional local Catch2 checkout")
    set(CATCH_BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(CATCH_INSTALL_DOCS OFF CACHE BOOL "" FORCE)
    set(CATCH_INSTALL_EXTRAS OFF CACHE BOOL "" FORCE)
    if(LIGHTHOST_CATCH2_DIR)
        set(catch2_SOURCE_DIR "${LIGHTHOST_CATCH2_DIR}")
        add_subdirectory("${LIGHTHOST_CATCH2_DIR}" "${CMAKE_BINARY_DIR}/Catch2")
    else()
        FetchContent_Declare(Catch2
            URL https://github.com/catchorg/Catch2/archive/refs/tags/v3.8.1.tar.gz
            URL_HASH SHA256=18b3f70ac80fccc340d8c6ff0f339b2ae64944782f8d2fca2bd705cf47cadb79
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
        FetchContent_MakeAvailable(Catch2)
    endif()
    list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
    include(Catch)

    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME release-performance-report-analysis COMMAND "${Python3_EXECUTABLE}" -X utf8 "${CMAKE_CURRENT_SOURCE_DIR}/Tests/test_performance_analysis.py")
        set_tests_properties(release-performance-report-analysis PROPERTIES TIMEOUT 30)
    endif()
    add_executable(LightHostModernCallbackMeasurementTests Tests/CallbackMeasurementTests.cpp)
    target_include_directories(LightHostModernCallbackMeasurementTests PRIVATE Source)
    target_compile_definitions(LightHostModernCallbackMeasurementTests PRIVATE NOMINMAX)
    target_link_libraries(LightHostModernCallbackMeasurementTests PRIVATE Catch2::Catch2WithMain)
    catch_discover_tests(LightHostModernCallbackMeasurementTests
        TEST_PREFIX "callback-performance-measurement::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 15)
    add_executable(LightHostModernMeterTests Tests/MeterTests.cpp)
    target_include_directories(LightHostModernMeterTests PRIVATE Source)
    target_compile_definitions(LightHostModernMeterTests PRIVATE NOMINMAX)
    target_link_libraries(LightHostModernMeterTests PRIVATE Catch2::Catch2WithMain)
    catch_discover_tests(LightHostModernMeterTests
        TEST_PREFIX "audio-rms-peak-and-clipping::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 15)
    add_executable(LightHostModernRuntimeProfileTests Tests/RuntimeProfileTests.cpp)
    target_include_directories(LightHostModernRuntimeProfileTests PRIVATE Source)
    target_compile_definitions(LightHostModernRuntimeProfileTests PRIVATE NOMINMAX)
    target_link_libraries(LightHostModernRuntimeProfileTests PRIVATE Catch2::Catch2WithMain)
    catch_discover_tests(LightHostModernRuntimeProfileTests
        TEST_PREFIX "runtime-profile-isolation::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 15)
    add_executable(LightHostModernOperationRegistryTests Tests/OperationRegistryTests.cpp)
    target_include_directories(LightHostModernOperationRegistryTests PRIVATE Source)
    target_compile_definitions(LightHostModernOperationRegistryTests PRIVATE NOMINMAX)
    target_link_libraries(LightHostModernOperationRegistryTests PRIVATE Catch2::Catch2WithMain)
    catch_discover_tests(LightHostModernOperationRegistryTests
        TEST_PREFIX "ipc-operation-retention::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 15)
    add_executable(LightHostModernIpcTests Tests/IpcTests.cpp)
    target_include_directories(LightHostModernIpcTests PRIVATE Source)
    target_compile_definitions(LightHostModernIpcTests PRIVATE NOMINMAX)
    target_link_libraries(LightHostModernIpcTests PRIVATE Catch2::Catch2WithMain)
    catch_discover_tests(LightHostModernIpcTests
        TEST_PREFIX "ipc-lifetime-and-transport::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 15)
    if(MSVC)
        add_executable(LightHostModernWinUiTransportTests Tests/WinUiTransportTests.cpp)
        set(_program_files_x86 "ProgramFiles(x86)")
        find_path(LIGHTHOST_CPPWINRT_INCLUDE_DIR winrt/Windows.Foundation.h
            HINTS "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots;KitsRoot10]/Include/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/cppwinrt"
                  "$ENV{${_program_files_x86}}/Windows Kits/10/Include/${CMAKE_SYSTEM_VERSION}/cppwinrt"
            REQUIRED)
        target_include_directories(LightHostModernWinUiTransportTests PRIVATE WinUI/LightHostModern.WinUI "${LIGHTHOST_CPPWINRT_INCLUDE_DIR}")
        target_compile_definitions(LightHostModernWinUiTransportTests PRIVATE NOMINMAX)
        target_link_libraries(LightHostModernWinUiTransportTests PRIVATE windowsapp Catch2::Catch2WithMain)
        set_property(TARGET LightHostModernWinUiTransportTests PROPERTY CXX_STANDARD 20)
        target_compile_options(LightHostModernWinUiTransportTests PRIVATE /utf-8)
        catch_discover_tests(LightHostModernWinUiTransportTests
            TEST_PREFIX "winui-json-and-async-transport::"
            DISCOVERY_MODE PRE_TEST
            PROPERTIES LABELS "unit" TIMEOUT 20)
        add_executable(LightHostModernLateTransportTests Tests/LateTransportTests.cpp)
        target_include_directories(LightHostModernLateTransportTests PRIVATE WinUI/LightHostModern.WinUI "${LIGHTHOST_CPPWINRT_INCLUDE_DIR}")
        target_compile_definitions(LightHostModernLateTransportTests PRIVATE NOMINMAX)
        target_link_libraries(LightHostModernLateTransportTests PRIVATE windowsapp Catch2::Catch2)
        set_property(TARGET LightHostModernLateTransportTests PROPERTY CXX_STANDARD 20)
        target_compile_options(LightHostModernLateTransportTests PRIVATE /utf-8)
        catch_discover_tests(LightHostModernLateTransportTests
            TEST_PREFIX "winui-late-operation-reconciliation::"
            DISCOVERY_MODE PRE_TEST
            PROPERTIES LABELS "unit" TIMEOUT 20)
    endif()
endif()

set(LIGHTHOST_JUCE_DIR "" CACHE PATH "Optional local JUCE checkout")
set(LIGHTHOST_VST3_SDK_DIR "" CACHE PATH "Optional local VST3 SDK checkout")
set(LIGHTHOST_VST2_SDK_DIR "" CACHE PATH "Optional local VST2 SDK root. Must contain pluginterfaces/vst2.x/aeffect.h")
set(LIGHTHOST_ENABLE_VST2 "AUTO" CACHE STRING "VST2 host support: AUTO, ON, or OFF")
set_property(CACHE LIGHTHOST_ENABLE_VST2 PROPERTY STRINGS AUTO ON OFF)
set(LIGHTHOST_VST2_PROVIDER "XAYMAR" CACHE STRING "VST2 header provider: LEGACY or XAYMAR")
set_property(CACHE LIGHTHOST_VST2_PROVIDER PROPERTY STRINGS LEGACY XAYMAR)
set(LIGHTHOST_ASIO_SDK_DIR "" CACHE PATH "Optional local ASIO SDK checkout")

if(LIGHTHOST_JUCE_DIR)
    # Local source checkouts remain untouched by the bounded MIDI accessor.
    set(juce_SOURCE_DIR "${CMAKE_BINARY_DIR}/juce-lighthost")
    file(COPY "${LIGHTHOST_JUCE_DIR}/" DESTINATION "${juce_SOURCE_DIR}" PATTERN ".git" EXCLUDE)
    include("${CMAKE_CURRENT_SOURCE_DIR}/Utilities/PatchJuce.cmake")
    add_subdirectory("${juce_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/JUCE")
else()
    FetchContent_Declare(juce
        GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
        GIT_TAG 7c9d3783b127263d72bb65fe0a7e2dc8a02a7ac2) # JUCE 8.0.13
    FetchContent_MakeAvailable(juce)
    include("${CMAKE_CURRENT_SOURCE_DIR}/Utilities/PatchJuce.cmake")
endif()

if(LIGHTHOST_VST3_SDK_DIR)
    set(vst3sdk_SOURCE_DIR "${LIGHTHOST_VST3_SDK_DIR}")
else()
    FetchContent_Declare(vst3sdk
        GIT_REPOSITORY https://github.com/steinbergmedia/vst3sdk.git
        GIT_TAG 9fad9770f2ae8542ab1a548a68c1ad1ac690abe0 # VST3 3.8.0 build 66
        SOURCE_SUBDIR cmake-skip)
    FetchContent_MakeAvailable(vst3sdk)
endif()

juce_set_vst3_sdk_path("${vst3sdk_SOURCE_DIR}")

if(BUILD_TESTING)
    add_subdirectory(Tests/ScenarioPlugin scn EXCLUDE_FROM_ALL)
endif()

if(BUILD_TESTING)
    add_executable(LightHostModernPluginInstanceTests Tests/PluginInstanceTests.cpp)
    target_include_directories(LightHostModernPluginInstanceTests PRIVATE Source)
    target_compile_definitions(LightHostModernPluginInstanceTests PRIVATE JUCE_USE_CURL=0 JUCE_WEB_BROWSER=0 NOMINMAX)
    target_compile_options(LightHostModernPluginInstanceTests PRIVATE /utf-8)
    target_link_libraries(LightHostModernPluginInstanceTests PRIVATE juce::juce_audio_processors_headless juce::juce_cryptography Catch2::Catch2WithMain)
    catch_discover_tests(LightHostModernPluginInstanceTests
        TEST_PREFIX "plugin-instance-identity-and-legacy-adapter::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 20)
    add_executable(LightHostModernPreferenceMigrationTests Tests/PreferenceMigrationTests.cpp)
    target_include_directories(LightHostModernPreferenceMigrationTests PRIVATE Source)
    target_compile_definitions(LightHostModernPreferenceMigrationTests PRIVATE JUCE_USE_CURL=0 NOMINMAX)
    target_link_libraries(LightHostModernPreferenceMigrationTests PRIVATE juce::juce_data_structures juce::juce_cryptography Catch2::Catch2WithMain)
    # Allow CI headroom for round-tripping an escaped 100,000-level XML value.
    catch_discover_tests(LightHostModernPreferenceMigrationTests
        TEST_PREFIX "product-preference-migration::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 45)
    add_executable(LightHostModernSessionTests Tests/SessionPersistenceTests.cpp Source/SessionStore.cpp)
    target_include_directories(LightHostModernSessionTests PRIVATE Source)
    target_compile_definitions(LightHostModernSessionTests PRIVATE JUCE_USE_CURL=0 JUCE_WEB_BROWSER=0 NOMINMAX)
    target_compile_options(LightHostModernSessionTests PRIVATE /utf-8)
    target_link_libraries(LightHostModernSessionTests PRIVATE juce::juce_audio_processors_headless juce::juce_cryptography Catch2::Catch2WithMain)
    catch_discover_tests(LightHostModernSessionTests
        TEST_PREFIX "session-atomic-persistence-and-recovery::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 30)
    add_executable(LightHostModernProtocolTests Tests/ProtocolTests.cpp)
    target_include_directories(LightHostModernProtocolTests PRIVATE Source)
    target_compile_definitions(LightHostModernProtocolTests PRIVATE JUCE_USE_CURL=0 NOMINMAX)
    target_link_libraries(LightHostModernProtocolTests PRIVATE juce::juce_core Catch2::Catch2WithMain)
    catch_discover_tests(LightHostModernProtocolTests
        TEST_PREFIX "ipc-versioned-protocol::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 15)

    add_executable(LightHostModernStateSyncTests Tests/StateSyncTests.cpp)
    target_include_directories(LightHostModernStateSyncTests PRIVATE Source)
    target_compile_definitions(LightHostModernStateSyncTests PRIVATE JUCE_USE_CURL=0 NOMINMAX)
    target_link_libraries(LightHostModernStateSyncTests PRIVATE juce::juce_core Catch2::Catch2WithMain)
    catch_discover_tests(LightHostModernStateSyncTests
        TEST_PREFIX "state-events-and-immutable-snapshots::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 20)
    add_executable(LightHostModernDevicePolicyTests Tests/DevicePolicyTests.cpp)
    target_include_directories(LightHostModernDevicePolicyTests PRIVATE Source)
    target_compile_definitions(LightHostModernDevicePolicyTests PRIVATE JUCE_USE_CURL=0 NOMINMAX)
    target_link_libraries(LightHostModernDevicePolicyTests PRIVATE juce::juce_audio_devices Catch2::Catch2WithMain)
    catch_discover_tests(LightHostModernDevicePolicyTests
        TEST_PREFIX "device-creation-policy::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 15)
    add_executable(LightHostModernDeviceRecoveryTests Tests/DeviceRecoveryTests.cpp Source/DeviceController.cpp)
    target_include_directories(LightHostModernDeviceRecoveryTests PRIVATE Source)
    target_compile_definitions(LightHostModernDeviceRecoveryTests PRIVATE JUCE_USE_CURL=0 NOMINMAX)
    target_link_libraries(LightHostModernDeviceRecoveryTests PRIVATE juce::juce_audio_devices juce::juce_data_structures juce::juce_cryptography Catch2::Catch2WithMain)
    catch_discover_tests(LightHostModernDeviceRecoveryTests
        TEST_PREFIX "device-recovery-scenarios::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 20)
endif()

string(TOUPPER "${LIGHTHOST_VST2_PROVIDER}" LIGHTHOST_VST2_PROVIDER_UPPER)
if(NOT LIGHTHOST_VST2_PROVIDER_UPPER MATCHES "^(LEGACY|XAYMAR)$")
    message(FATAL_ERROR "LIGHTHOST_VST2_PROVIDER must be LEGACY or XAYMAR.")
endif()

set(LIGHTHOST_VST2_INCLUDE_DIRS "")
set(LIGHTHOST_VST2_SEARCH_DIRS)
if(LIGHTHOST_VST2_PROVIDER_UPPER STREQUAL "XAYMAR")
    FetchContent_Declare(xaymar_vst2sdk
        URL https://github.com/Xaymar/vst2sdk/archive/refs/tags/v0.4.0.zip
        URL_HASH SHA256=de2bad3db73f5e062f3b9a258207a7eacec396ecf069f2f029f7c6424f85896b
        SOURCE_SUBDIR cmake-skip
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_MakeAvailable(xaymar_vst2sdk)

    set(LIGHTHOST_VST2_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty/XaymarVST2JuceShim/include"
        "${xaymar_vst2sdk_SOURCE_DIR}/include")

    if(NOT EXISTS "${xaymar_vst2sdk_SOURCE_DIR}/include/vst.h")
        message(FATAL_ERROR "Xaymar vst2sdk was not fetched correctly. Expected include/vst.h.")
    endif()

    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty/XaymarVST2JuceShim/include/pluginterfaces/vst2.x/aeffect.h")
        message(FATAL_ERROR "Xaymar VST2 JUCE shim headers are missing.")
    endif()
else()
    if(LIGHTHOST_VST2_SDK_DIR)
        list(APPEND LIGHTHOST_VST2_SEARCH_DIRS "${LIGHTHOST_VST2_SDK_DIR}")
    endif()
    if(DEFINED ENV{LIGHTHOST_VST2_SDK_DIR})
        list(APPEND LIGHTHOST_VST2_SEARCH_DIRS "$ENV{LIGHTHOST_VST2_SDK_DIR}")
    endif()
    list(APPEND LIGHTHOST_VST2_SEARCH_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty/VST2_SDK"
        "${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty/vst2"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/VST2_SDK"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/vst2"
        "${vst3sdk_SOURCE_DIR}")

    foreach(LIGHTHOST_VST2_CANDIDATE IN LISTS LIGHTHOST_VST2_SEARCH_DIRS)
        if(LIGHTHOST_VST2_INCLUDE_DIRS)
            break()
        endif()

        if(EXISTS "${LIGHTHOST_VST2_CANDIDATE}/pluginterfaces/vst2.x/aeffect.h"
                AND EXISTS "${LIGHTHOST_VST2_CANDIDATE}/pluginterfaces/vst2.x/aeffectx.h")
            set(LIGHTHOST_VST2_INCLUDE_DIRS "${LIGHTHOST_VST2_CANDIDATE}")
        elseif(EXISTS "${LIGHTHOST_VST2_CANDIDATE}/aeffect.h"
                AND EXISTS "${LIGHTHOST_VST2_CANDIDATE}/aeffectx.h"
                AND LIGHTHOST_VST2_CANDIDATE MATCHES "pluginterfaces[/\\]vst2\\.x$")
            get_filename_component(LIGHTHOST_VST2_PLUGINTERFACES_DIR "${LIGHTHOST_VST2_CANDIDATE}" DIRECTORY)
            get_filename_component(LIGHTHOST_VST2_INCLUDE_DIRS "${LIGHTHOST_VST2_PLUGINTERFACES_DIR}" DIRECTORY)
        endif()
    endforeach()
endif()

if(LIGHTHOST_VST2_INCLUDE_DIRS AND LIGHTHOST_VST2_PROVIDER_UPPER STREQUAL "LEGACY")
    list(GET LIGHTHOST_VST2_INCLUDE_DIRS 0 LIGHTHOST_VST2_LEGACY_INCLUDE_DIR)
    set(LIGHTHOST_VST2_SDK_DIR "${LIGHTHOST_VST2_LEGACY_INCLUDE_DIR}" CACHE PATH "Optional local VST2 SDK root. Must contain pluginterfaces/vst2.x/aeffect.h" FORCE)
endif()

string(TOUPPER "${LIGHTHOST_ENABLE_VST2}" LIGHTHOST_ENABLE_VST2_UPPER)
if(NOT LIGHTHOST_ENABLE_VST2_UPPER MATCHES "^(AUTO|ON|OFF)$")
    message(FATAL_ERROR "LIGHTHOST_ENABLE_VST2 must be AUTO, ON, or OFF.")
endif()

set(LIGHTHOST_PLUGINHOST_VST2 0)
if(LIGHTHOST_ENABLE_VST2_UPPER STREQUAL "ON")
    if(NOT LIGHTHOST_VST2_INCLUDE_DIRS)
        message(FATAL_ERROR "VST2 support was requested, but aeffect.h/aeffectx.h were not found. Set LIGHTHOST_VST2_SDK_DIR to a folder containing pluginterfaces/vst2.x.")
    endif()
    set(LIGHTHOST_PLUGINHOST_VST2 1)
elseif(LIGHTHOST_ENABLE_VST2_UPPER STREQUAL "AUTO" AND LIGHTHOST_VST2_INCLUDE_DIRS)
    set(LIGHTHOST_PLUGINHOST_VST2 1)
endif()

if(LIGHTHOST_PLUGINHOST_VST2)
    message(STATUS "VST2 host support enabled using ${LIGHTHOST_VST2_PROVIDER_UPPER}: ${LIGHTHOST_VST2_INCLUDE_DIRS}")
else()
    message(STATUS "VST2 host support disabled. Set LIGHTHOST_ENABLE_VST2=ON and configure LIGHTHOST_VST2_PROVIDER/LIGHTHOST_VST2_SDK_DIR to enable it.")
endif()

if(LIGHTHOST_ASIO_SDK_DIR)
    set(asio_sdk_SOURCE_DIR "${LIGHTHOST_ASIO_SDK_DIR}")
else()
    FetchContent_Declare(asio_sdk
        GIT_REPOSITORY https://github.com/audiosdk/asio.git
        GIT_TAG 496a0765b8bb9c26f764f22f9a9712a937177db2
        SOURCE_SUBDIR cmake-skip)
    FetchContent_MakeAvailable(asio_sdk)
endif()

set(LIGHTHOST_ASIO_INCLUDE_DIR "${asio_sdk_SOURCE_DIR}/common")
if(NOT EXISTS "${LIGHTHOST_ASIO_INCLUDE_DIR}/iasiodrv.h")
    message(FATAL_ERROR "ASIO SDK not found. Expected iasiodrv.h in ${LIGHTHOST_ASIO_INCLUDE_DIR}")
endif()

add_library(LightHostModernCore STATIC)

target_sources(LightHostModernCore
    PRIVATE
        Source/AudioEngine.cpp
        Source/IsolatedPlugin.cpp
        Source/OperatingProfiles.cpp
        Source/SessionStore.cpp
        Source/DeviceController.cpp
        Source/PluginWindow.cpp
        Source/RealtimeHostProcessor.cpp
        Source/PluginScanController.cpp)

target_include_directories(LightHostModernCore
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/Source"
    PRIVATE
        "${LIGHTHOST_ASIO_INCLUDE_DIR}"
        ${LIGHTHOST_VST2_INCLUDE_DIRS})

target_compile_definitions(LightHostModernCore
    PUBLIC
        JUCE_ASIO=1
        JUCE_ASIO_USE_EXTERNAL_SDK=1
        JUCE_CONTENT_SHARING=0
        JUCE_DIRECTSOUND=1
        JUCE_PLUGINHOST_AU=0
        JUCE_PLUGINHOST_LADSPA=0
        JUCE_PLUGINHOST_LV2=0
        JUCE_PLUGINHOST_VST=${LIGHTHOST_PLUGINHOST_VST2}
        JUCE_PLUGINHOST_VST3=1
        JUCE_USE_CAMERA=0
        JUCE_USE_CDBURNER=0
        JUCE_USE_CDREADER=0
        JUCE_USE_CURL=0
        JUCE_VST3_HOST_CROSS_PLATFORM_UID=1
        JUCE_WASAPI=1
        JUCE_WEB_BROWSER=0)

target_link_libraries(LightHostModernCore
    PUBLIC
        juce::juce_audio_processors
        juce::juce_cryptography
        juce::juce_audio_utils
        juce::juce_gui_extra
        juce::juce_recommended_config_flags
        juce::juce_recommended_lto_flags
        juce::juce_recommended_warning_flags)

juce_add_gui_app(LightHostModern
    BUNDLE_ID "com.lighthost.app"
    ICON_BIG "${CMAKE_CURRENT_SOURCE_DIR}/Icon/logo.png"
    COMPANY_NAME "LightHostModern"
    PRODUCT_NAME "LightHostModern")

if(BUILD_TESTING)
    add_library(LightHostModernTestFixturesLib STATIC
        Tests/Harness/TestFixtures.h
        Tests/Harness/TestFixtures.cpp)
    target_include_directories(LightHostModernTestFixturesLib
        PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Tests"
        PRIVATE "${LIGHTHOST_ASIO_INCLUDE_DIR}" ${LIGHTHOST_VST2_INCLUDE_DIRS})
    target_compile_definitions(LightHostModernTestFixturesLib PUBLIC NOMINMAX)
    target_compile_options(LightHostModernTestFixturesLib PRIVATE /utf-8)
    target_link_libraries(LightHostModernTestFixturesLib PUBLIC LightHostModernCore msi bcrypt winhttp shell32)

    add_executable(LightHostModernTestTool Tests/Harness/TestToolMain.cpp)
    target_compile_options(LightHostModernTestTool PRIVATE /utf-8)
    target_include_directories(LightHostModernTestTool PRIVATE "${LIGHTHOST_ASIO_INCLUDE_DIR}" ${LIGHTHOST_VST2_INCLUDE_DIRS})
    target_link_libraries(LightHostModernTestTool PRIVATE LightHostModernTestFixturesLib)

    add_library(LightHostModernIntegrationHarness STATIC
        Tests/Harness/IntegrationHarness.h
        Tests/Harness/NamedPipeIpcClient.h
        Tests/Harness/NamedPipeIpcClient.cpp
        Tests/Harness/ProcessInspect.h
        Tests/Harness/ProcessInspect.cpp
        Tests/Harness/IsolatedHostFixture.h
        Tests/Harness/IsolatedHostFixture.cpp)
    target_include_directories(LightHostModernIntegrationHarness
        PUBLIC
            "${CMAKE_CURRENT_SOURCE_DIR}/Tests"
            "${CMAKE_CURRENT_SOURCE_DIR}/Source"
            "${LIGHTHOST_ASIO_INCLUDE_DIR}"
            ${LIGHTHOST_VST2_INCLUDE_DIRS})
    target_compile_definitions(LightHostModernIntegrationHarness
        PUBLIC NOMINMAX
        PRIVATE "LIGHTHOST_TEST_SOURCE_DIR=L\"${CMAKE_CURRENT_SOURCE_DIR}\"")
    target_compile_options(LightHostModernIntegrationHarness PUBLIC /utf-8)
    target_link_libraries(LightHostModernIntegrationHarness
        PUBLIC
            LightHostModernTestFixturesLib
            LightHostModernCore
            bcrypt
            shell32)

    add_executable(LightHostModernIntegrationTests
        Tests/Integration/BackgroundReleaseIntegrationTests.cpp
        Tests/Integration/CallbackMeasurementIntegrationTests.cpp
        Tests/Integration/HardwareIntegrationTests.cpp
        Tests/Integration/HostCommandConcurrencyTests.cpp
        Tests/Integration/InstanceIntegrationTests.cpp
        Tests/Integration/IsolatedAudioIntegrationTests.cpp
        Tests/Integration/IsolatedHostIntegrationTests.cpp
        Tests/Integration/MeterTransportIntegrationTests.cpp
        Tests/Integration/MixerIntegrationTests.cpp
        Tests/Integration/PluginPreferencesIntegrationTests.cpp
        Tests/Integration/PortableUpdateIntegrationTests.cpp
        Tests/Integration/ProfileDigestBenchmarkTests.cpp
        Tests/Integration/ProfileEditIsolationTests.cpp
        Tests/Integration/ProfileIntegrationTests.cpp
        Tests/Integration/RealPluginIdentityIntegrationTests.cpp
        Tests/Integration/ScanIntegrationTests.cpp
        Tests/Integration/SessionIntegrationTests.cpp
        Tests/Integration/SettingsResetIntegrationTests.cpp
        Tests/Integration/StateIntegrationTests.cpp)
    target_link_libraries(LightHostModernIntegrationTests PRIVATE LightHostModernIntegrationHarness Catch2::Catch2WithMain)
    add_dependencies(LightHostModernIntegrationTests
        LightHostModern LightHostModernUpdateHelperBaselineFixture LHFixture_VST3)
    catch_discover_tests(LightHostModernIntegrationTests
        TEST_SPEC "[integration]"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "integration" TIMEOUT 180)

    add_executable(LightHostModernIntegrationHarnessTests Tests/IntegrationHarnessTests.cpp)
    target_link_libraries(LightHostModernIntegrationHarnessTests
        PRIVATE
            LightHostModernIntegrationHarness
            Catch2::Catch2)
    catch_discover_tests(LightHostModernIntegrationHarnessTests
        TEST_PREFIX "integration-harness::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 30)

    add_executable(LightHostModernRealtimeTests Tests/RealtimeTests.cpp Source/RealtimeAllocationAudit.cpp)
    target_compile_definitions(LightHostModernRealtimeTests PRIVATE NOMINMAX)
    target_link_libraries(LightHostModernRealtimeTests PRIVATE LightHostModernCore Catch2::Catch2WithMain)
    target_include_directories(LightHostModernRealtimeTests PRIVATE "${LIGHTHOST_ASIO_INCLUDE_DIR}" ${LIGHTHOST_VST2_INCLUDE_DIRS})
    catch_discover_tests(LightHostModernRealtimeTests
        TEST_PREFIX "realtime-channels-segments-and-bypass::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 30)
    add_executable(LightHostModernPluginAutosaveTests Tests/PluginAutosaveTests.cpp)
    target_compile_definitions(LightHostModernPluginAutosaveTests PRIVATE NOMINMAX)
    target_link_libraries(LightHostModernPluginAutosaveTests PRIVATE LightHostModernCore Catch2::Catch2WithMain)
    target_include_directories(LightHostModernPluginAutosaveTests PRIVATE "${LIGHTHOST_ASIO_INCLUDE_DIR}" ${LIGHTHOST_VST2_INCLUDE_DIRS})
    catch_discover_tests(LightHostModernPluginAutosaveTests
        TEST_PREFIX "plugin-autosave-during-playback::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 30)
    # Opt-in real modules run in their own process under the Python deadline.
    # CTest remains self-contained and never downloads third-party binaries.
    add_executable(LightHostModernRealPluginTests EXCLUDE_FROM_ALL Tests/RealPluginTests.cpp Source/RealtimeAllocationAudit.cpp)
    target_link_libraries(LightHostModernRealPluginTests PRIVATE LightHostModernCore)
    target_include_directories(LightHostModernRealPluginTests PRIVATE "${LIGHTHOST_ASIO_INCLUDE_DIR}" ${LIGHTHOST_VST2_INCLUDE_DIRS})
endif()

juce_add_console_app(LightHostModernScanner PRODUCT_NAME "LightHostModernScanner")
target_sources(LightHostModernScanner PRIVATE Source/ScannerMain.cpp)
target_link_libraries(LightHostModernScanner PRIVATE LightHostModernCore)
target_include_directories(LightHostModernScanner PRIVATE "${LIGHTHOST_ASIO_INCLUDE_DIR}" ${LIGHTHOST_VST2_INCLUDE_DIRS})
set_target_properties(LightHostModernScanner PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/LightHostModern_artefacts/$<CONFIG>")
add_dependencies(LightHostModern LightHostModernScanner)

juce_add_console_app(LightHostModernWorker PRODUCT_NAME "LightHostModernWorker")
target_sources(LightHostModernWorker PRIVATE Source/PluginWorkerMain.cpp)
target_link_libraries(LightHostModernWorker PRIVATE LightHostModernCore avrt)
target_include_directories(LightHostModernWorker PRIVATE "${LIGHTHOST_ASIO_INCLUDE_DIR}" ${LIGHTHOST_VST2_INCLUDE_DIRS})
target_compile_definitions(LightHostModernWorker PRIVATE LIGHTHOST_WORKER_TEST_FIXTURES=0)
set_target_properties(LightHostModernWorker PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/LightHostModern_artefacts/$<CONFIG>")
add_dependencies(LightHostModern LightHostModernWorker)
if(BUILD_TESTING)
    juce_add_console_app(LightHostModernWorkerFixture PRODUCT_NAME "LightHostModernWorkerFixture")
    target_sources(LightHostModernWorkerFixture PRIVATE Source/PluginWorkerMain.cpp)
    target_link_libraries(LightHostModernWorkerFixture PRIVATE LightHostModernCore avrt)
    target_include_directories(LightHostModernWorkerFixture PRIVATE "${LIGHTHOST_ASIO_INCLUDE_DIR}" ${LIGHTHOST_VST2_INCLUDE_DIRS})
    target_compile_definitions(LightHostModernWorkerFixture PRIVATE LIGHTHOST_WORKER_TEST_FIXTURES=1)
    add_executable(LightHostModernIsolatedPluginTests Tests/IsolatedPluginTests.cpp Source/RealtimeAllocationAudit.cpp)
    target_compile_definitions(LightHostModernIsolatedPluginTests PRIVATE NOMINMAX)
    target_link_libraries(LightHostModernIsolatedPluginTests PRIVATE LightHostModernCore Catch2::Catch2)
    target_include_directories(LightHostModernIsolatedPluginTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Tests" "${LIGHTHOST_ASIO_INCLUDE_DIR}" ${LIGHTHOST_VST2_INCLUDE_DIRS})
    add_dependencies(LightHostModernIsolatedPluginTests LightHostModernWorkerFixture)
    catch_discover_tests(LightHostModernIsolatedPluginTests
        TEST_PREFIX "isolated-plugin-crash-hang-and-audio::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 100
                   ENVIRONMENT "LIGHTHOST_WORKER_FIXTURE=$<TARGET_FILE:LightHostModernWorkerFixture>")
    # Opt-in batch and per-module JSON runner; deliberately excluded from CTest discovery.
    add_executable(LightHostModernIsolatedRealPluginTests EXCLUDE_FROM_ALL
        Tests/IsolatedRealPluginTests.cpp Tests/IsolatedRealPluginBatchTests.cpp)
    target_link_libraries(LightHostModernIsolatedRealPluginTests PRIVATE LightHostModernCore Catch2::Catch2)
    target_include_directories(LightHostModernIsolatedRealPluginTests PRIVATE "${LIGHTHOST_ASIO_INCLUDE_DIR}" ${LIGHTHOST_VST2_INCLUDE_DIRS})
    add_dependencies(LightHostModernIsolatedRealPluginTests LightHostModernWorker)
endif()

add_library(LightHostModernInstallerActions SHARED Source/InstallerActions.cpp)
target_link_libraries(LightHostModernInstallerActions PRIVATE msi)
target_compile_options(LightHostModernInstallerActions PRIVATE /utf-8)
set_target_properties(LightHostModernInstallerActions PROPERTIES
    CXX_STANDARD 17 MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/installer-actions/$<CONFIG>")
add_dependencies(LightHostModern LightHostModernInstallerActions)

juce_add_console_app(LightHostModernUpdateHelper PRODUCT_NAME "LightHostModernUpdateHelper")
target_sources(LightHostModernUpdateHelper PRIVATE Source/UpdateHelperMain.cpp)
target_include_directories(LightHostModernUpdateHelper PRIVATE Source)
target_compile_definitions(LightHostModernUpdateHelper PRIVATE JUCE_USE_CURL=0 JUCE_WEB_BROWSER=0 NOMINMAX LIGHTHOST_APP_VERSION="${PROJECT_VERSION}")
target_compile_options(LightHostModernUpdateHelper PRIVATE /utf-8)
target_link_libraries(LightHostModernUpdateHelper PRIVATE juce::juce_core msi bcrypt winhttp shell32 version)
set_target_properties(LightHostModernUpdateHelper PROPERTIES
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/LightHostModern_artefacts/$<CONFIG>")
add_dependencies(LightHostModern LightHostModernUpdateHelper)

juce_add_gui_app(LightHostModernLauncher PRODUCT_NAME "LightHostModernLauncher" ICON_BIG "${CMAKE_CURRENT_SOURCE_DIR}/Icon/logo.png")
target_sources(LightHostModernLauncher PRIVATE Source/PortableLauncherMain.cpp)
target_include_directories(LightHostModernLauncher PRIVATE Source)
target_compile_definitions(LightHostModernLauncher PRIVATE JUCE_USE_CURL=0 JUCE_WEB_BROWSER=0 NOMINMAX)
target_compile_options(LightHostModernLauncher PRIVATE /utf-8)
target_link_libraries(LightHostModernLauncher PRIVATE juce::juce_core msi bcrypt winhttp shell32)
set_target_properties(LightHostModernLauncher PROPERTIES
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/LightHostModern_artefacts/$<CONFIG>")
add_dependencies(LightHostModern LightHostModernLauncher)

add_executable(LightHostModernLegacyLauncher WIN32 Source/LegacyLauncher.cpp)
set_target_properties(LightHostModernLegacyLauncher PROPERTIES OUTPUT_NAME "Light Host Modern"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/LightHostModern_artefacts/$<CONFIG>")
foreach(legacy_name IN ITEMS LightHostScanner LightHostUpdateHelper LightHostWinUI)
    add_custom_command(TARGET LightHostModernLegacyLauncher POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:LightHostModernLegacyLauncher>"
            "$<TARGET_FILE_DIR:LightHostModernLegacyLauncher>/${legacy_name}.exe")
endforeach()
add_dependencies(LightHostModern LightHostModernLegacyLauncher)

# JUCE's resource command does not track Info.txt itself. Regenerate version
# resources when project metadata changes, including in incremental builds.
foreach(app_target IN ITEMS LightHostModern LightHostModernScanner LightHostModernWorker LightHostModernUpdateHelper LightHostModernLauncher)
    get_target_property(app_generated_sources ${app_target} JUCE_GENERATED_SOURCES_DIRECTORY)
    get_target_property(app_info_file ${app_target} JUCE_INFO_FILE)
    add_custom_command(OUTPUT "${app_generated_sources}/${app_target}_resources.rc"
        APPEND DEPENDS "${app_info_file}")
endforeach()

if(BUILD_TESTING)
    add_executable(LightHostModernUpdateTests Tests/UpdateTests.cpp)
    # Local portable upgrade integration only: the release helper refuses its
    # own version, so exercise its unchanged source with an older fixture gate.
    # This target has no production dependency or packaging/staging rule.
    add_executable(LightHostModernUpdateHelperBaselineFixture Source/UpdateHelperMain.cpp)
    target_include_directories(LightHostModernUpdateHelperBaselineFixture PRIVATE Source)
    target_compile_definitions(LightHostModernUpdateHelperBaselineFixture PRIVATE
        JUCE_USE_CURL=0 JUCE_WEB_BROWSER=0 NOMINMAX LIGHTHOST_APP_VERSION="1.9.9")
    target_compile_options(LightHostModernUpdateHelperBaselineFixture PRIVATE /utf-8)
    target_link_libraries(LightHostModernUpdateHelperBaselineFixture PRIVATE juce::juce_core msi bcrypt winhttp shell32 version)
    set_target_properties(LightHostModernUpdateHelperBaselineFixture PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test-fixtures/$<CONFIG>")
    add_executable(LightHostModernLegacyMigrationTests Tests/LegacyMigrationTests.cpp)
    target_include_directories(LightHostModernLegacyMigrationTests PRIVATE Source)
    target_compile_definitions(LightHostModernLegacyMigrationTests PRIVATE JUCE_USE_CURL=0 NOMINMAX)
    target_link_libraries(LightHostModernLegacyMigrationTests PRIVATE juce::juce_core msi bcrypt winhttp shell32 version Catch2::Catch2WithMain)
    catch_discover_tests(LightHostModernLegacyMigrationTests
        TEST_PREFIX "legacy-cleanup-boundaries::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 15)
    target_include_directories(LightHostModernUpdateTests PRIVATE Source)
    target_compile_definitions(LightHostModernUpdateTests PRIVATE JUCE_USE_CURL=0 JUCE_WEB_BROWSER=0 NOMINMAX)
    target_compile_options(LightHostModernUpdateTests PRIVATE /utf-8)
    target_link_libraries(LightHostModernUpdateTests PRIVATE juce::juce_core msi bcrypt winhttp shell32 Catch2::Catch2WithMain)
    catch_discover_tests(LightHostModernUpdateTests
        TEST_PREFIX "update-streaming-validation-and-application::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 30)
    if(MSVC)
        add_executable(LightHostModernUpdateHelperAuthorityTests Tests/UpdateHelperAuthorityTests.cpp)
        target_include_directories(LightHostModernUpdateHelperAuthorityTests PRIVATE Tests WinUI/LightHostModern.WinUI "${LIGHTHOST_CPPWINRT_INCLUDE_DIR}")
        target_compile_definitions(LightHostModernUpdateHelperAuthorityTests PRIVATE NOMINMAX)
        target_link_libraries(LightHostModernUpdateHelperAuthorityTests PRIVATE windowsapp msi bcrypt winhttp shell32 Catch2::Catch2)
        set_property(TARGET LightHostModernUpdateHelperAuthorityTests PROPERTY CXX_STANDARD 20)
        target_compile_options(LightHostModernUpdateHelperAuthorityTests PRIVATE /utf-8)
        add_dependencies(LightHostModernUpdateHelperAuthorityTests LightHostModern LightHostModernUpdateHelper
            LightHostModernScanner LightHostModernLauncher)
        catch_discover_tests(LightHostModernUpdateHelperAuthorityTests
            TEST_PREFIX "updater-helper-launch-authority::"
            DISCOVERY_MODE PRE_TEST
            EXTRA_ARGS
                --host-exe "$<TARGET_FILE:LightHostModern>"
                --helper-exe "$<TARGET_FILE:LightHostModernUpdateHelper>"
                --winui-exe "${CMAKE_CURRENT_SOURCE_DIR}/WinUI/x64/$<CONFIG>/LightHostModern.WinUI/LightHostModernWinUI.exe"
                --scanner-exe "$<TARGET_FILE:LightHostModernScanner>"
                --launcher-exe "$<TARGET_FILE:LightHostModernLauncher>"
            PROPERTIES LABELS "unit" TIMEOUT 85)
    endif()
endif()

if(BUILD_TESTING)
    add_executable(LightHostModernScanProcessTests Tests/ScanProcessTests.cpp)
    target_include_directories(LightHostModernScanProcessTests PRIVATE Source)
    target_compile_definitions(LightHostModernScanProcessTests PRIVATE NOMINMAX)
    target_link_libraries(LightHostModernScanProcessTests PRIVATE Catch2::Catch2 shell32)
    catch_discover_tests(LightHostModernScanProcessTests
        TEST_PREFIX "scanner-process-lifetime::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 15)

    add_executable(LightHostModernUiLifetimeTests Tests/UiProcessLifetimeTests.cpp)
    target_include_directories(LightHostModernUiLifetimeTests PRIVATE Source)
    target_compile_definitions(LightHostModernUiLifetimeTests PRIVATE NOMINMAX)
    target_link_libraries(LightHostModernUiLifetimeTests PRIVATE Catch2::Catch2 shell32)
    catch_discover_tests(LightHostModernUiLifetimeTests
        TEST_PREFIX "ui-process-lifetime::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 20)

    add_executable(LightHostModernVerboseLogTests Tests/VerboseLogTests.cpp)
    target_include_directories(LightHostModernVerboseLogTests PRIVATE Source)
    target_compile_definitions(LightHostModernVerboseLogTests PRIVATE NOMINMAX)
    target_compile_options(LightHostModernVerboseLogTests PRIVATE /utf-8)
    target_link_libraries(LightHostModernVerboseLogTests PRIVATE Catch2::Catch2 shell32)
    catch_discover_tests(LightHostModernVerboseLogTests
        TEST_PREFIX "verbose-capture-lifecycle-and-export::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 30)

    add_executable(LightHostModernScanWorkerFixture Tests/Harness/ScanWorkerFixtureMain.cpp)
    target_compile_definitions(LightHostModernScanWorkerFixture PRIVATE NOMINMAX)
    target_link_libraries(LightHostModernScanWorkerFixture PRIVATE LightHostModernCore)
    target_include_directories(LightHostModernScanWorkerFixture PRIVATE "${LIGHTHOST_ASIO_INCLUDE_DIR}" ${LIGHTHOST_VST2_INCLUDE_DIRS})

    add_executable(LightHostModernScanControllerTests Tests/ScanControllerTests.cpp)
    target_compile_definitions(LightHostModernScanControllerTests PRIVATE NOMINMAX)
    target_link_libraries(LightHostModernScanControllerTests PRIVATE LightHostModernCore Advapi32 Catch2::Catch2WithMain)
    target_include_directories(LightHostModernScanControllerTests PRIVATE "${LIGHTHOST_ASIO_INCLUDE_DIR}" ${LIGHTHOST_VST2_INCLUDE_DIRS})
    add_dependencies(LightHostModernScanControllerTests LightHostModernScanWorkerFixture)
    catch_discover_tests(LightHostModernScanControllerTests
        TEST_PREFIX "scanner-controller-results::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 30
                   ENVIRONMENT "LIGHTHOST_SCAN_WORKER_FIXTURE=$<TARGET_FILE:LightHostModernScanWorkerFixture>")

    add_executable(LightHostModernScanCacheTests Tests/ScanCacheJournalTests.cpp)
    target_compile_definitions(LightHostModernScanCacheTests PRIVATE NOMINMAX)
    target_link_libraries(LightHostModernScanCacheTests PRIVATE LightHostModernCore Catch2::Catch2)
    target_include_directories(LightHostModernScanCacheTests PRIVATE "${LIGHTHOST_ASIO_INCLUDE_DIR}" ${LIGHTHOST_VST2_INCLUDE_DIRS})
    catch_discover_tests(LightHostModernScanCacheTests
        TEST_PREFIX "scanner-cache-journal-recovery::"
        DISCOVERY_MODE PRE_TEST
        PROPERTIES LABELS "unit" TIMEOUT 20)
endif()

juce_generate_juce_header(LightHostModern)
set_target_properties(LightHostModern PROPERTIES OUTPUT_NAME "LightHostModern")

target_sources(LightHostModern
    PRIVATE
        Source/DebugLog.cpp
        Source/HostIpcServer.cpp
        Source/HostStartup.cpp
        Source/IconMenu.cpp
        Source/PluginTrayMenu.cpp)

if(LIGHTHOST_REALTIME_AUDIT)
    target_sources(LightHostModern PRIVATE Source/RealtimeAllocationAudit.cpp)
    target_compile_definitions(LightHostModern PRIVATE LIGHTHOST_REALTIME_AUDIT=1)
endif()

target_include_directories(LightHostModern
    PRIVATE
        "${LIGHTHOST_ASIO_INCLUDE_DIR}"
        ${LIGHTHOST_VST2_INCLUDE_DIRS})

juce_add_binary_data(LightHostModernData
    SOURCES
        Icon/logo.png
        Icon/logo-black.png
        Icon/logo-white.png)

juce_add_binary_data(LightHostModernLocales
    NAMESPACE LightHostModernLocales
    HEADER_NAME LightHostModernLocales.h
    SOURCES WinUI/LightHostModern.WinUI/Locales/en-us.json WinUI/LightHostModern.WinUI/Locales/pt-br.json)

target_compile_definitions(LightHostModern
    PRIVATE
        JUCE_APPLICATION_NAME_STRING="$<TARGET_PROPERTY:LightHostModern,JUCE_PRODUCT_NAME>"
        JUCE_APPLICATION_VERSION_STRING="$<TARGET_PROPERTY:LightHostModern,JUCE_VERSION>")

target_link_libraries(LightHostModern
    PRIVATE
        LightHostModernCore
        LightHostModernData
        LightHostModernLocales
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_lto_flags
        juce::juce_recommended_warning_flags)

install(TARGETS LightHostModern LightHostModernScanner LightHostModernWorker
    LightHostModernUpdateHelper
    RUNTIME DESTINATION . COMPONENT Runtime CONFIGURATIONS Release)
install(FILES license DESTINATION . RENAME LICENSE COMPONENT Runtime)
install(FILES THIRD-PARTY-NOTICES.txt DESTINATION . COMPONENT Runtime)
install(DIRECTORY ThirdParty/Licenses/ DESTINATION Licenses COMPONENT Runtime)

if(MSVC)
    # Use the redist for the Visual Studio toolchain and target architecture.
    set(CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS_SKIP TRUE)
    include(InstallRequiredSystemLibraries)
    foreach(crt IN ITEMS msvcp140.dll vcruntime140.dll vcruntime140_1.dll)
        if(NOT EXISTS "${MSVC_CRT_DIR}/${crt}")
            message(FATAL_ERROR "Missing ${crt}. Install the Visual Studio x64 C++ redistributable files.")
        endif()
    endforeach()
    file(GLOB lighthost_crt "${MSVC_CRT_DIR}/*.dll")
    install(PROGRAMS ${lighthost_crt} DESTINATION . COMPONENT Runtime CONFIGURATIONS Release)
    # The shell is launched from its own directory and resolves its own DLLs.
    install(PROGRAMS ${lighthost_crt}
        DESTINATION WinUI/x64/Release/LightHostModern.WinUI COMPONENT Runtime CONFIGURATIONS Release)
endif()
