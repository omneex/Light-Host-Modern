#pragma once
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>
#include <juce_events/juce_events.h>
#include <memory>

namespace lightHostModern::tests
{
class JuceGuiTestListener final : public Catch::EventListenerBase
{
public:
    using Catch::EventListenerBase::EventListenerBase;

    void testRunStarting(Catch::TestRunInfo const&) override
    {
        juceInit = std::make_unique<juce::ScopedJuceInitialiser_GUI>();
    }

    void testRunEnded(Catch::TestRunStats const&) override
    {
        juceInit.reset();
    }

private:
    std::unique_ptr<juce::ScopedJuceInitialiser_GUI> juceInit;
};
}

#define LIGHTHOST_REGISTER_JUCE_GUI_LISTENER() \
    CATCH_REGISTER_LISTENER(lightHostModern::tests::JuceGuiTestListener)
