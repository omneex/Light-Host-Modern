#include "UpdateContract.h"
#include <catch2/catch_test_macros.hpp>
#include <juce_core/juce_core.h>
#include <Windows.h>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;
namespace {
std::wstring environment(const wchar_t* key)
{
    const auto size = GetEnvironmentVariableW(key, nullptr, 0);
    if (!size) return {};
    std::wstring value(size, L'\0');
    const auto used = GetEnvironmentVariableW(key, value.data(), size);
    if (!used || used >= size) throw std::runtime_error("Unable to read environment variable");
    value.resize(used);
    return value;
}
fs::path executablePath()
{
    std::wstring buffer(32768, L'\0');
    const auto count = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (!count || count >= buffer.size()) throw std::runtime_error("Cannot resolve runner executable");
    buffer.resize(count);
    return fs::path(buffer);
}
struct Handle {
    HANDLE value = nullptr;
    explicit Handle(HANDLE h = nullptr) : value(h) {}
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};
DWORD runModule(const fs::path& runner, const fs::path& worker, const std::wstring& format,
                const fs::path& module, const fs::path& report, DWORD timeout)
{
    Handle job(CreateJobObjectW(nullptr, nullptr));
    if (!job.value) throw std::runtime_error("Cannot create runner job");
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        throw std::runtime_error("Cannot configure runner job");
    using lightHostModern::update::quoteArgument;
    auto command = quoteArgument(runner.wstring()) + L" --single-plugin " + quoteArgument(worker.wstring()) + L" "
        + quoteArgument(format) + L" " + quoteArgument(module.wstring()) + L" " + quoteArgument(report.wstring());
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); startup.dwFlags = STARTF_USESHOWWINDOW; startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(runner.c_str(), command.data(), nullptr, nullptr, FALSE,
                        CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child))
        throw std::runtime_error("Cannot start per-plugin runner");
    Handle process(child.hProcess), thread(child.hThread);
    if (!AssignProcessToJobObject(job.value, process.value)) {
        TerminateProcess(process.value, 1); WaitForSingleObject(process.value, 5000);
        throw std::runtime_error("Cannot isolate per-plugin runner");
    }
    if (ResumeThread(thread.value) == static_cast<DWORD>(-1)) throw std::runtime_error("Cannot resume per-plugin runner");
    const auto wait = WaitForSingleObject(process.value, timeout);
    if (wait == WAIT_TIMEOUT) {
        TerminateJobObject(job.value, 1); WaitForSingleObject(process.value, 5000);
        throw std::runtime_error("Plugin test timed out: " + module.u8string());
    }
    if (wait != WAIT_OBJECT_0) throw std::runtime_error("Cannot wait for per-plugin runner");
    DWORD exitCode = 0;
    if (!GetExitCodeProcess(process.value, &exitCode)) throw std::runtime_error("Cannot read per-plugin runner exit code");
    if (!fs::exists(report)) throw std::runtime_error("Plugin test crashed before report: " + module.u8string());
    return exitCode;
}
juce::File file(const fs::path& path) { return juce::File(juce::String(path.c_str())); }

void recordModuleExit(juce::DynamicObject& report, DWORD exitCode)
{
    if (exitCode != 0) {
        report.setProperty("passed", false);
        report.setProperty("runnerExitCode", juce::int64(exitCode));
    }
}
}

TEST_CASE("Isolated plugin summary requires a clean runner exit", "[isolated-plugin-summary]")
{
    auto report = juce::JSON::parse(juce::String(R"({"passed":true})"));
    auto* fields = report.getDynamicObject();
    REQUIRE(fields != nullptr);
    recordModuleExit(*fields, 0);
    CHECK(static_cast<bool>(report["passed"]));
    recordModuleExit(*fields, 23);
    CHECK_FALSE(static_cast<bool>(report["passed"]));
    CHECK(juce::int64(report["runnerExitCode"]) == 23);
    recordModuleExit(*fields, 0);
    CHECK_FALSE(static_cast<bool>(report["passed"]));
}

TEST_CASE("Isolated real plugin batch", "[.real-plugin][isolated-real-plugin]")
{
    const auto input = environment(L"LIGHTHOST_ISOLATED_REAL_PLUGIN_PATHS");
    REQUIRE_FALSE(input.empty());
    const auto modules = juce::JSON::parse(juce::String(input.c_str()));
    REQUIRE(modules.isArray());
    REQUIRE(modules.size() > 0);
    const auto exe = executablePath();
    const auto buildOverride = environment(L"LIGHTHOST_TEST_BUILD_DIR");
    const auto build = buildOverride.empty() ? exe.parent_path().parent_path() : fs::absolute(buildOverride);
    const auto workerOverride = environment(L"LIGHTHOST_WORKER_EXE");
    const auto runner = build / L"Release" / L"LightHostModernIsolatedRealPluginTests.exe";
    const auto worker = workerOverride.empty() ? build / L"LightHostModern_artefacts" / L"Release" / L"LightHostModernWorker.exe" : fs::absolute(workerOverride);
    const auto formatOverride = environment(L"LIGHTHOST_ISOLATED_REAL_FORMAT");
    const auto format = formatOverride.empty() ? std::wstring(L"VST3") : formatOverride;
    const auto timeoutText = environment(L"LIGHTHOST_ISOLATED_REAL_TIMEOUT_SECONDS");
    const auto seconds = timeoutText.empty() ? 120LL : std::stoll(timeoutText);
    REQUIRE(seconds > 0);
    REQUIRE(seconds <= MAXDWORD / 1000);
    auto findRoot = [](fs::path root) {
        while (!fs::exists(root / L"CMakeLists.txt") && root.has_parent_path() && root != root.parent_path()) root = root.parent_path();
        return fs::exists(root / L"CMakeLists.txt") ? root : fs::path{};
    };
    auto root = findRoot(exe.parent_path());
    if (root.empty()) root = findRoot(fs::current_path());
    REQUIRE_FALSE(root.empty());
    const auto outputOverride = environment(L"LIGHTHOST_ISOLATED_REAL_OUTPUT_DIRECTORY");
    const auto uuidText = juce::Uuid().toString().removeCharacters("-");
    const auto output = outputOverride.empty() ? root / L"out" / L"isolated-real-plugins" / std::wstring(uuidText.toWideCharPointer()) : fs::absolute(outputOverride);
    REQUIRE_FALSE(fs::exists(output));
    REQUIRE(fs::create_directories(output));
    INFO("Reports: " << output.u8string());
    juce::Array<juce::var> results;
    for (int index = 0; index < modules.size(); ++index) {
        REQUIRE(modules[index].isString());
        const auto text = modules[index].toString();
        REQUIRE(text.isNotEmpty());
        const auto module = fs::absolute(fs::path(text.toWideCharPointer()));
        const auto report = output / (std::to_wstring(index + 1) + L".json");
        const auto exitCode = runModule(runner, worker, format, module, report, static_cast<DWORD>(seconds * 1000));
        const auto result = juce::JSON::parse(file(report));
        auto* fields = result.getDynamicObject();
        REQUIRE(fields != nullptr);
        recordModuleExit(*fields, exitCode);
        results.add(result);
        std::cout << juce::JSON::toString(result) << '\n';
    }
    REQUIRE(file(output / L"results.json").replaceWithText(juce::JSON::toString(results.size() == 1 ? results[0] : juce::var(results), false)));
    for (int index = 0; index < results.size(); ++index) {
        const auto& result = results[index];
        INFO("Module: " << modules[index].toString().toStdString());
        REQUIRE(static_cast<bool>(result["passed"]));
    }
    std::cout << "PASS real-plugin isolated editor/audio/state/restore: " << output.u8string() << '\n';
}
