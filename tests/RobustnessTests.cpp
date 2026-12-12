#include "PluginProcessor.h"
#include "params/ParameterIds.h"
#include "TestHelpers.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <limits>
#include <vector>

#include <limits>
#include <random>

// Guarantees #5, #6, #8 (docs/design-brief.md):
//   5. NaN/Inf input -> finite output, dynamics keep working without reset().
//   6. Block larger than prepared -> processed in full, in chunks.
//   8. reset() clears envelopes and filter state (feed impulse, reset,
//      verify silence).
namespace
{
    void setParam (LancetAudioProcessor& processor, const char* id, float realValue)
    {
        auto* param = processor.apvts.getParameter (id);
        REQUIRE (param != nullptr);
        param->setValueNotifyingHost (param->convertTo0to1 (realValue));
    }

    void setParamNormalised (LancetAudioProcessor& processor, const char* id, float normalisedValue)
    {
        auto* param = processor.apvts.getParameter (id);
        REQUIRE (param != nullptr);
        param->setValueNotifyingHost (normalisedValue);
    }

    // Engages every band with a musically plausible, fairly aggressive
    // dynamic setting, so these robustness tests actually exercise the full
    // signal path (detectors, gain computers, filters) rather than mostly
    // idling on off/static bands.
    void engageAllBands (LancetAudioProcessor& processor)
    {
        static constexpr const char* onIds[] = { ParamIDs::b1On, ParamIDs::b2On, ParamIDs::b3On,
                                                   ParamIDs::b4On, ParamIDs::b5On, ParamIDs::b6On };
        static constexpr const char* rangeIds[] = { ParamIDs::b1Range, ParamIDs::b2Range, ParamIDs::b3Range,
                                                      ParamIDs::b4Range, ParamIDs::b5Range, ParamIDs::b6Range };
        static constexpr const char* thresholdIds[] = { ParamIDs::b1Threshold, ParamIDs::b2Threshold, ParamIDs::b3Threshold,
                                                          ParamIDs::b4Threshold, ParamIDs::b5Threshold, ParamIDs::b6Threshold };

        for (const auto* id : onIds)
            setParamNormalised (processor, id, 1.0f);

        for (const auto* id : rangeIds)
            setParam (processor, id, -9.0f);

        for (const auto* id : thresholdIds)
            setParam (processor, id, -35.0f);
    }
}

TEST_CASE ("Silence produces silence (and no NaN/Inf)", "[robustness]")
{
    LancetAudioProcessor processor;
    processor.prepareToPlay (48000.0, 512);
    engageAllBands (processor);

    juce::AudioBuffer<float> buffer (2, 512);
    buffer.clear();

    juce::MidiBuffer midi;

    for (int i = 0; i < 8; ++i)
        CHECK_NOTHROW (processor.processBlock (buffer, midi));

    CHECK (TestHelpers::allSamplesFinite (buffer));
}

namespace
{
    enum class Poison { mainInput, sidechain };

    // Poisons one block, then - without reset() - runs a loud clean tone and
    // requires finite output and bands that still move. Band 3 sits on the
    // tone; with Listen engaged the output is its detector feed.
    void checkRecoveryWithoutReset (Poison where, float poison, bool listen)
    {
        LancetAudioProcessor processor;

        juce::AudioProcessor::BusesLayout layout;
        layout.inputBuses.add (juce::AudioChannelSet::stereo());
        layout.inputBuses.add (juce::AudioChannelSet::stereo());
        layout.outputBuses.add (juce::AudioChannelSet::stereo());
        REQUIRE (processor.setBusesLayout (layout));

        processor.prepareToPlay (48000.0, 512);

        setParamNormalised (processor, ParamIDs::b3On, 1.0f);
        setParam (processor, ParamIDs::b3Freq, 1000.0f);
        setParam (processor, ParamIDs::b3Range, -9.0f);
        setParam (processor, ParamIDs::b3Threshold, -40.0f);
        setParamNormalised (processor, "b3_listen", listen ? 1.0f : 0.0f);
        setParamNormalised (processor, "b3_scSource", where == Poison::sidechain ? 1.0f : 0.0f);
        // Pushes huge finite input over the float range in the trim stage.
        setParam (processor, ParamIDs::inTrim, 12.0f);

        juce::AudioBuffer<float> buffer (4, 512);
        juce::MidiBuffer midi;

        const auto fill = [&buffer] (int block)
        {
            TestHelpers::fillWithSine (buffer, 48000.0, 1000.0, 0.5f, static_cast<juce::int64> (block) * 512);
        };

        const auto mainBusIsFinite = [&buffer]
        {
            for (int channel = 0; channel < 2; ++channel)
                for (int i = 0; i < 512; ++i)
                    if (! std::isfinite (buffer.getSample (channel, i)))
                        return false;

            return true;
        };

        fill (0);
        const auto first = where == Poison::sidechain ? 2 : 0;
        buffer.setSample (first, 100, poison);
        buffer.setSample (first + 1, 100, poison);
        processor.processBlock (buffer, midi);
        CHECK (mainBusIsFinite());

        for (int block = 1; block <= 200; ++block)
        {
            fill (block);
            processor.processBlock (buffer, midi);
            REQUIRE (mainBusIsFinite());
        }

        CHECK (processor.getBandGainReductionDb (2) < -1.0f);
        CHECK (buffer.getMagnitude (0, 0, 512) > 0.01f);
    }
}

TEST_CASE ("One non-finite or huge sample does not disable dynamics or Listen, without reset()", "[robustness]")
{
    const auto where = GENERATE (Poison::mainInput, Poison::sidechain);
    const auto poison = GENERATE (std::numeric_limits<float>::quiet_NaN(),
                                  std::numeric_limits<float>::infinity(),
                                  -std::numeric_limits<float>::infinity(),
                                  std::numeric_limits<float>::max());
    const auto listen = GENERATE (false, true);

    CAPTURE (static_cast<int> (where), poison, listen);
    checkRecoveryWithoutReset (where, poison, listen);
}

TEST_CASE ("Denormal-range input produces no NaN/Inf output", "[robustness]")
{
    LancetAudioProcessor processor;
    processor.prepareToPlay (48000.0, 512);
    engageAllBands (processor);

    constexpr int numSamples = 512;
    juce::AudioBuffer<float> buffer (2, numSamples);

    const auto denormalValue = std::numeric_limits<float>::denorm_min() * 4.0f;

    for (int channel = 0; channel < buffer.getNumChannels(); ++channel)
    {
        auto* data = buffer.getWritePointer (channel);

        for (int sample = 0; sample < numSamples; ++sample)
            data[sample] = (sample % 2 == 0) ? denormalValue : -denormalValue;
    }

    juce::MidiBuffer midi;

    for (int i = 0; i < 8; ++i)
        CHECK_NOTHROW (processor.processBlock (buffer, midi));

    CHECK (TestHelpers::allSamplesFinite (buffer));
}

TEST_CASE ("Zero-sample buffer does not crash processBlock", "[robustness]")
{
    LancetAudioProcessor processor;
    processor.prepareToPlay (48000.0, 512);

    juce::AudioBuffer<float> buffer (2, 0);
    juce::MidiBuffer midi;

    CHECK_NOTHROW (processor.processBlock (buffer, midi));
    CHECK (buffer.getNumSamples() == 0);
}

TEST_CASE ("A block larger than prepared is processed in full, like the same audio in prepared-size blocks", "[robustness]")
{
    const auto run = [] (int hostBlockSize)
    {
        LancetAudioProcessor processor;
        engageAllBands (processor);
        setParam (processor, ParamIDs::outTrim, 12.0f);
        processor.prepareToPlay (48000.0, 128);

        juce::AudioBuffer<float> audio (2, 4096);
        TestHelpers::fillWithSine (audio, 48000.0, 1000.0, 0.2f);
        juce::MidiBuffer midi;

        for (int start = 0; start < audio.getNumSamples(); start += hostBlockSize)
        {
            juce::AudioBuffer<float> view (audio.getArrayOfWritePointers(), 2, start, hostBlockSize);
            processor.processBlock (view, midi);
        }

        return audio;
    };

    const auto oversized = run (4096);
    const auto reference = run (128);

    for (int channel = 0; channel < 2; ++channel)
        for (int sample = 0; sample < 4096; ++sample)
            REQUIRE (std::abs (oversized.getSample (channel, sample) - reference.getSample (channel, sample)) < 1.0e-5f);
}

TEST_CASE ("reset() clears filter/envelope state: an impulse's ringing is silenced by reset()", "[robustness]")
{
    LancetAudioProcessor processor;
    processor.prepareToPlay (48000.0, 4096);

    // High-Q resonant bell so any un-cleared filter state rings audibly.
    setParamNormalised (processor, ParamIDs::b3On, 1.0f);
    setParam (processor, ParamIDs::b3Freq, 1000.0f);
    setParam (processor, ParamIDs::b3Q, 10.0f);
    setParam (processor, ParamIDs::b3Gain, 12.0f);
    setParam (processor, ParamIDs::b3Range, 0.0f);

    juce::AudioBuffer<float> impulse (2, 4096);
    impulse.clear();
    impulse.setSample (0, 0, 1.0f);
    impulse.setSample (1, 0, 1.0f);

    juce::MidiBuffer midi;
    processor.processBlock (impulse, midi);

    // The resonant filter's ringing tail should still be clearly audible
    // this far after the impulse (this is the negative control proving the
    // scenario actually exercises filter memory before reset() clears it).
    CHECK (TestHelpers::peakAbsolute (impulse) > 1.0e-4f);

    CHECK_NOTHROW (processor.reset());

    juce::AudioBuffer<float> silence (2, 4096);
    silence.clear();
    processor.processBlock (silence, midi);

    CHECK (TestHelpers::allSamplesFinite (silence));
    CHECK (TestHelpers::peakAbsolute (silence) < 1.0e-6f);
}

TEST_CASE ("Rapid parameter automation across many blocks produces no NaN/Inf", "[robustness]")
{
    LancetAudioProcessor processor;
    processor.prepareToPlay (48000.0, 256);

    std::mt19937 rng (1234);
    std::uniform_real_distribution<float> unit (0.0f, 1.0f);

    juce::MidiBuffer midi;

    for (int block = 0; block < 100; ++block)
    {
        for (int band = 1; band <= LancetEngine::numBands; ++band)
        {
            const auto prefix = "b" + juce::String (band) + "_";

            setParamNormalised (processor, (prefix + "on").toRawUTF8(), unit (rng) > 0.5f ? 1.0f : 0.0f);
            setParam (processor, (prefix + "freq").toRawUTF8(), 20.0f + unit (rng) * 19980.0f);
            setParam (processor, (prefix + "q").toRawUTF8(), 0.3f + unit (rng) * 11.7f);
            setParam (processor, (prefix + "gain").toRawUTF8(), -12.0f + unit (rng) * 24.0f);
            setParam (processor, (prefix + "range").toRawUTF8(), -12.0f + unit (rng) * 24.0f);
            setParam (processor, (prefix + "thresh").toRawUTF8(), -60.0f + unit (rng) * 60.0f);
            // v0.2.0-widened ranges (docs/design-brief.md) - sweeps the new
            // 0.1 ms/500 ms and 5 ms/1500 ms boundary regions too.
            setParam (processor, (prefix + "attack").toRawUTF8(), 0.1f + unit (rng) * 499.9f);
            setParam (processor, (prefix + "release").toRawUTF8(), 5.0f + unit (rng) * 1495.0f);
            // v0.2.0's two opt-in booleans, plus v0.3.0's Saturation
            // (docs/voicing-notes.md) - randomised so this sweep also
            // exercises the auto-release, gain/Q-coupling, and saturation
            // code paths, not just their inert-off default.
            setParamNormalised (processor, (prefix + "autoRelease").toRawUTF8(), unit (rng) > 0.5f ? 1.0f : 0.0f);
            setParamNormalised (processor, (prefix + "gainQ").toRawUTF8(), unit (rng) > 0.5f ? 1.0f : 0.0f);
            setParamNormalised (processor, (prefix + "sat").toRawUTF8(), unit (rng) > 0.5f ? 1.0f : 0.0f);
        }

        setParam (processor, ParamIDs::inTrim, -12.0f + unit (rng) * 24.0f);
        setParam (processor, ParamIDs::outTrim, -12.0f + unit (rng) * 24.0f);
        setParam (processor, ParamIDs::mix, unit (rng) * 100.0f);

        juce::AudioBuffer<float> buffer (2, 256);
        TestHelpers::fillWithSine (buffer, 48000.0, 200.0 + unit (rng) * 4000.0, 0.7f);

        CHECK_NOTHROW (processor.processBlock (buffer, midi));
        CHECK (TestHelpers::allSamplesFinite (buffer));
    }
}

//==============================================================================
// v0.4.0 (SOTA brief T14): the sidechain bus is a second path by which
// arbitrary host data reaches the DSP, and a detector poisoned by a NaN on it
// would be indistinguishable from a broken plugin. The per-sample SVF is also
// a new recursion that a non-finite value could get stuck inside, so both are
// swept here.
TEST_CASE ("NaN/Inf on the sidechain bus cannot poison the detector or the band", "[robustness][sidechain]")
{
    LancetAudioProcessor processor;

    juce::AudioProcessor::BusesLayout layout;
    layout.inputBuses.add (juce::AudioChannelSet::stereo());
    layout.inputBuses.add (juce::AudioChannelSet::stereo());
    layout.outputBuses.add (juce::AudioChannelSet::stereo());
    REQUIRE (processor.setBusesLayout (layout));

    processor.prepareToPlay (48000.0, 512);

    const auto setParam = [&processor] (const char* id, float realValue)
    {
        auto* param = processor.apvts.getParameter (id);
        REQUIRE (param != nullptr);
        param->setValueNotifyingHost (param->convertTo0to1 (realValue));
    };

    const auto setNormalised = [&processor] (const char* id, float normalised)
    {
        auto* param = processor.apvts.getParameter (id);
        REQUIRE (param != nullptr);
        param->setValueNotifyingHost (normalised);
    };

    for (int band = 1; band <= LancetEngine::numBands; ++band)
    {
        const auto prefix = "b" + juce::String (band) + "_";
        setNormalised ((prefix + "on").toRawUTF8(), 1.0f);
        setParam ((prefix + "range").toRawUTF8(), -9.0f);
        setParam ((prefix + "thresh").toRawUTF8(), -40.0f);
        setNormalised ((prefix + "scSource").toRawUTF8(), 1.0f); // External - reads the poisoned bus
        setNormalised ((prefix + "sat").toRawUTF8(), 1.0f);
    }

    juce::AudioBuffer<float> buffer (4, 512);
    juce::MidiBuffer midi;

    // Poison the sidechain channels only; the main input stays clean.
    for (int block = 0; block < 4; ++block)
    {
        buffer.clear();
        TestHelpers::fillWithSine (buffer, 48000.0, 1000.0, 0.5f, static_cast<juce::int64> (block) * 512);

        for (int channel = 2; channel < 4; ++channel)
        {
            auto* data = buffer.getWritePointer (channel);

            for (int i = 0; i < 512; ++i)
                data[i] = (i % 3 == 0) ? std::numeric_limits<float>::quiet_NaN()
                                        : (i % 3 == 1 ? std::numeric_limits<float>::infinity() : 0.5f);
        }

        CHECK_NOTHROW (processor.processBlock (buffer, midi));
    }

    // Recovery: clean audio in, finite audio out, on the same instance and
    // without a reset() - the engine has to dig itself out.
    for (int block = 0; block < 40; ++block)
    {
        buffer.clear();
        TestHelpers::fillWithSine (buffer, 48000.0, 1000.0, 0.5f, static_cast<juce::int64> (block) * 512);
        processor.processBlock (buffer, midi);
    }

    juce::AudioBuffer<float> mainOnly (2, 512);
    mainOnly.copyFrom (0, 0, buffer, 0, 0, 512);
    mainOnly.copyFrom (1, 0, buffer, 1, 0, 512);

    CHECK (TestHelpers::allSamplesFinite (mainOnly));
    CHECK (TestHelpers::peakAbsolute (mainOnly) > 0.01f); // not silenced either
}

TEST_CASE ("Randomised sweeps of every parameter, including the v0.4.0 additions, stay finite", "[robustness]")
{
    LancetAudioProcessor processor;

    juce::AudioProcessor::BusesLayout layout;
    layout.inputBuses.add (juce::AudioChannelSet::stereo());
    layout.inputBuses.add (juce::AudioChannelSet::stereo());
    layout.outputBuses.add (juce::AudioChannelSet::stereo());
    REQUIRE (processor.setBusesLayout (layout));

    processor.prepareToPlay (48000.0, 256);

    std::vector<juce::RangedAudioParameter*> allParams;

    for (auto* param : processor.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*> (param))
            allParams.push_back (ranged);

    REQUIRE (allParams.size() == 89);

    juce::Random random (20260726);
    juce::AudioBuffer<float> buffer (4, 256);
    juce::MidiBuffer midi;

    for (int block = 0; block < 200; ++block)
    {
        for (auto* param : allParams)
            param->setValueNotifyingHost (random.nextFloat());

        TestHelpers::fillWithSine (buffer, 48000.0, 1000.0, 0.8f, static_cast<juce::int64> (block) * 256);
        CHECK_NOTHROW (processor.processBlock (buffer, midi));

        juce::AudioBuffer<float> mainOnly (2, 256);
        mainOnly.copyFrom (0, 0, buffer, 0, 0, 256);
        mainOnly.copyFrom (1, 0, buffer, 1, 0, 256);

        REQUIRE (TestHelpers::allSamplesFinite (mainOnly));
    }
}

// =========================================================================
// Fleet audit class 2b (issue #23): the decaying-tail denormal guard.
//
// The fleet ships with JUCE_DSP_ENABLE_SNAP_TO_ZERO=0 and relies wholly on
// the juce::ScopedNoDenormals held across processBlock() for its denormal
// discipline. This test proves that reliance for Lancet's recursive state:
// six bands' bell/shelf biquads, their detectors' bandpass filters and
// dual (main + fast auto-release) envelope followers, and the DryWetMixer
// path. A loud burst charges everything, then digital silence must leave
//   (a) no subnormal output samples (FP_ZERO/FP_NORMAL only) - guaranteed
//       while the ScopedNoDenormals holds, tripped on every platform the
//       moment anyone drops it or adds a path outside its scope;
//   (b) an exact-zero rest - a state parked on a small-but-normal rounding
//       fixed point (the Miserere#46 failure class, ~1e-34 on x86,
//       sustained indefinitely) fails this even with FTZ on;
//   (c) silent blocks no dearer than busy blocks - the audible symptom of
//       denormal grinding on Intel is a plugin that slows down exactly
//       when the track goes quiet. Both timed loops share one body, so
//       the ratio isolates DSP cost. The 10x bound derives from the
//       failure mode (Intel's subnormal microcode assist costs 10-100x
//       per op) and not from noise: scheduler jitter on a mean over ~840
//       blocks stays within a few tens of percent.
TEST_CASE ("After a loud burst, a silent tail decays to exact-zero rest with no denormal residue",
           "[robustness][denormal]")
{
    constexpr double sampleRate = 48000.0;
    constexpr int blockSize = 512;

    LancetAudioProcessor processor;

    // All six bands compressing hard, with saturation and auto-release
    // engaged so the ADAA saturator state and the fast envelope get charged
    // alongside the main envelopes and band filters.
    engageAllBands (processor);

    static constexpr const char* satIds[] = { ParamIDs::b1Sat, ParamIDs::b2Sat, ParamIDs::b3Sat,
                                              ParamIDs::b4Sat, ParamIDs::b5Sat, ParamIDs::b6Sat };
    static constexpr const char* autoReleaseIds[] = { ParamIDs::b1AutoRelease, ParamIDs::b2AutoRelease,
                                                      ParamIDs::b3AutoRelease, ParamIDs::b4AutoRelease,
                                                      ParamIDs::b5AutoRelease, ParamIDs::b6AutoRelease };

    for (const auto* id : satIds)
        setParamNormalised (processor, id, 1.0f);

    for (const auto* id : autoReleaseIds)
        setParamNormalised (processor, id, 1.0f);

    processor.prepareToPlay (sampleRate, blockSize);

    juce::AudioBuffer<float> buffer (2, blockSize);
    juce::MidiBuffer midi;

    constexpr auto blocksPerSecond = static_cast<int> (sampleRate) / blockSize;

    // Two seconds of hot programme, timing the second second with the same
    // loop body as the silent loop below.
    for (int block = 0; block < blocksPerSecond; ++block)
    {
        TestHelpers::fillWithSine (buffer, sampleRate, 220.0, 0.9f,
                                   static_cast<juce::int64> (block) * blockSize);
        processor.processBlock (buffer, midi);
    }

    const auto busyStart = juce::Time::getHighResolutionTicks();

    for (int block = 0; block < blocksPerSecond; ++block)
    {
        TestHelpers::fillWithSine (buffer, sampleRate, 220.0, 0.9f,
                                   static_cast<juce::int64> (block) * blockSize);
        processor.processBlock (buffer, midi);
        REQUIRE (TestHelpers::allSamplesFinite (buffer));
    }

    const auto busyTicks = juce::Time::getHighResolutionTicks() - busyStart;

    // Ten seconds of digital silence. The first second legitimately carries
    // the band filters' ring-out and the envelopes' (possibly slow,
    // musical) release; after that, any surviving non-zero sample is a
    // parked state.
    constexpr int silentBlocks = 10 * blocksPerSecond;

    float worstTail = 0.0f;
    int subnormalSamples = 0;

    const auto silentStart = juce::Time::getHighResolutionTicks();

    for (int block = 0; block < silentBlocks; ++block)
    {
        buffer.clear();
        processor.processBlock (buffer, midi);
        REQUIRE (TestHelpers::allSamplesFinite (buffer));

        // The subnormal census runs from the FIRST silent block: with
        // FTZ/DAZ engaged no output sample can ever classify as subnormal,
        // while without it the decaying tail itself sweeps through the
        // subnormal range on its way down and trips this on every
        // platform. worstTail, by contrast, only counts after the
        // legitimate ring-out window.
        for (int channel = 0; channel < buffer.getNumChannels(); ++channel)
        {
            const auto* data = buffer.getReadPointer (channel);

            for (int sample = 0; sample < buffer.getNumSamples(); ++sample)
            {
                const auto classification = std::fpclassify (data[sample]);

                if (classification != FP_ZERO && classification != FP_NORMAL)
                    ++subnormalSamples;
            }
        }

        if (block < blocksPerSecond)
            continue;

        worstTail = juce::jmax (worstTail, TestHelpers::peakAbsolute (buffer));
    }

    const auto silentTicks = juce::Time::getHighResolutionTicks() - silentStart;

    INFO ("worst tail after 1 s of silence = " << worstTail
          << ", subnormal samples = " << subnormalSamples);

    // (a) FTZ discipline covers the whole output path.
    CHECK (subnormalSamples == 0);

    // (b) True rest - measured at exactly zero on both arm64 (native) and
    // x86_64 (Rosetta 2, SSE mul/add rounding like the Windows leg).
    CHECK (worstTail == 0.0f);

    // (c) Silence must not cost more than programme (derivation above).
    const auto busyPerBlock = static_cast<double> (busyTicks) / blocksPerSecond;
    const auto silentPerBlock = static_cast<double> (silentTicks) / silentBlocks;

    INFO ("silent block cost " << silentPerBlock << " ticks vs busy " << busyPerBlock);
    CHECK (silentPerBlock <= busyPerBlock * 10.0);

    // And the engine wakes up cleanly (a few blocks so the envelopes and
    // gain ramps settle back in).
    for (int block = 0; block < 8; ++block)
    {
        TestHelpers::fillWithSine (buffer, sampleRate, 220.0, 0.9f,
                                   static_cast<juce::int64> (block) * blockSize);
        processor.processBlock (buffer, midi);
        REQUIRE (TestHelpers::allSamplesFinite (buffer));
    }

    CHECK (TestHelpers::peakAbsolute (buffer) > 1.0e-3f);
}
