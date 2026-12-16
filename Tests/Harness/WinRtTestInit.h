#pragma once
#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_translate_exception.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>
#include <winrt/base.h>
#include <cstdint>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace lightHostModern::tests
{
class WinRtApartmentTestListener final : public Catch::EventListenerBase
{
public:
    using Catch::EventListenerBase::EventListenerBase;

    void testRunStarting(Catch::TestRunInfo const&) override
    {
        // C++/WinRT caches COM activation factories in process-wide statics torn down
        // after main(), and background work may still be draining, so keep MTA active.
        static std::once_flag initialized;
        std::call_once(initialized, [] {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
        });
    }
};

inline std::string formatHresultError(const winrt::hresult_error& error)
{
    std::ostringstream stream;
    stream << "winrt::hresult_error (0x" << std::hex << std::setw(8) << std::setfill('0')
           << static_cast<uint32_t>(error.code().value) << "): " << winrt::to_string(error.message());
    return stream.str();
}

// HostTransport runs transport callbacks on background threads and catches std::exception,
// so worker-thread checks record messages safely and throw to abort the simulated call.
class CallbackChecks
{
public:
    void expect(bool condition, const char* message)
    {
        if (!condition)
        {
            std::lock_guard<std::mutex> lock(mutex);
            failures.emplace_back(message);
            throw std::runtime_error(message);
        }
    }

    void verify()
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& failure : failures)
            FAIL_CHECK(failure);
        REQUIRE(failures.empty());
    }

private:
    std::mutex mutex;
    std::vector<std::string> failures;
};
}

#define LIGHTHOST_REGISTER_WINRT_LISTENER() \
    CATCH_REGISTER_LISTENER(lightHostModern::tests::WinRtApartmentTestListener) \
    CATCH_TRANSLATE_EXCEPTION(winrt::hresult_error const& error) \
    { \
        return lightHostModern::tests::formatHresultError(error); \
    }
