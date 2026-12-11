// Damaged and hostile session data (issue #40, LANCET-02 and LANCET-04).
#include "PluginProcessor.h"
#include "params/ParameterIds.h"
#include "TestHelpers.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <cmath>
#include <limits>
#include <vector>

namespace
{
    float plainValue (LancetAudioProcessor& processor, const char* id)
    {
        return processor.apvts.getRawParameterValue (id)->load();
    }

    void checkProducesAudio (LancetAudioProcessor& processor)
    {
        juce::AudioBuffer<float> buffer (2, 512);
        juce::MidiBuffer midi;

        for (int block = 0; block < 8; ++block)
        {
            TestHelpers::fillWithSine (buffer, 48000.0, 1000.0, 0.5f, static_cast<juce::int64> (block) * 512);
            processor.processBlock (buffer, midi);
        }

        CHECK (TestHelpers::allSamplesFinite (buffer));
        CHECK (TestHelpers::peakAbsolute (buffer) > 0.01f);
    }

    juce::MemoryBlock toStateBlob (const juce::XmlElement& xml)
    {
        juce::MemoryBlock blob;
        juce::AudioProcessor::copyXmlToBinary (xml, blob);
        return blob;
    }
}

TEST_CASE ("Non-finite values in session state load as defaults and stay audible", "[state][robustness]")
{
    const auto* text = GENERATE ("nan", "inf", "-inf", "1e999");
    CAPTURE (text);

    LancetAudioProcessor processor;
    processor.prepareToPlay (48000.0, 512);

    const auto defaultFrequency = plainValue (processor, ParamIDs::b3Freq);

    juce::XmlElement xml (processor.apvts.state.getType().toString());

    for (const auto* id : { ParamIDs::b3Freq, ParamIDs::b3Gain, ParamIDs::inTrim })
    {
        auto* child = xml.createNewChildElement ("PARAM");
        child->setAttribute ("id", id);
        child->setAttribute ("value", text);
    }

    const auto blob = toStateBlob (xml);
    processor.setStateInformation (blob.getData(), static_cast<int> (blob.getSize()));

    CHECK (plainValue (processor, ParamIDs::b3Freq) == defaultFrequency);
    CHECK (std::isfinite (plainValue (processor, ParamIDs::inTrim)));
    checkProducesAudio (processor);
}

TEST_CASE ("A NaN parameter value does not stick in the engine", "[robustness]")
{
    // The preset loader can put NaN straight into a parameter.
    LancetAudioProcessor processor;
    processor.prepareToPlay (48000.0, 512);

    for (const auto* id : { ParamIDs::b3Freq, ParamIDs::b3Gain, ParamIDs::inTrim })
        processor.apvts.getParameter (id)->setValueNotifyingHost (std::numeric_limits<float>::quiet_NaN());

    checkProducesAudio (processor);
}

TEST_CASE ("Malformed session state is ignored", "[state][robustness]")
{
    LancetAudioProcessor processor;
    processor.prepareToPlay (48000.0, 512);

    processor.apvts.getParameter (ParamIDs::b3Gain)->setValueNotifyingHost (0.75f);
    const auto gain = plainValue (processor, ParamIDs::b3Gain);

    juce::MemoryBlock valid;
    processor.getStateInformation (valid);

    processor.setStateInformation (nullptr, 0);
    processor.setStateInformation (valid.getData(), 10); // truncated

    const auto foreign = toStateBlob (juce::XmlElement ("SomethingElse"));
    processor.setStateInformation (foreign.getData(), static_cast<int> (foreign.getSize()));

    std::vector<char> garbage (1 << 20);
    juce::Random random (42);

    for (auto& byte : garbage)
        byte = static_cast<char> (random.nextInt (256));

    processor.setStateInformation (garbage.data(), static_cast<int> (garbage.size()));

    CHECK (plainValue (processor, ParamIDs::b3Gain) == gain);
    checkProducesAudio (processor);
}

TEST_CASE ("A non-numeric state version loads without crashing", "[state][robustness]")
{
    LancetAudioProcessor processor;
    processor.prepareToPlay (48000.0, 512);

    juce::XmlElement xml (processor.apvts.state.getType().toString());
    xml.setAttribute (LancetAudioProcessor::stateVersionAttribute, "abc");

    const auto blob = toStateBlob (xml);
    processor.setStateInformation (blob.getData(), static_cast<int> (blob.getSize()));

    checkProducesAudio (processor);
}
