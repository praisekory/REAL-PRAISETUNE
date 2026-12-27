#include "PluginProcessor.h"
#include "PluginEditor.h"

PraiseTuneAudioProcessor::PraiseTuneAudioProcessor()
    : AudioProcessor (BusesProperties()
                          .withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
                          .withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
      apvts (*this, nullptr, "PARAMS", createParameterLayout())
{
    keyParam       = apvts.getRawParameterValue ("key");
    scaleParam     = apvts.getRawParameterValue ("scale");
    retuneParam    = apvts.getRawParameterValue ("retune");
    amountParam    = apvts.getRawParameterValue ("amount");
    transposeParam = apvts.getRawParameterValue ("transpose");
    mixParam       = apvts.getRawParameterValue ("mix");
    stabParam      = apvts.getRawParameterValue ("stabilizer");
    for (int i = 0; i < 12; ++i)
    {
        flipParams[i] = apvts.getRawParameterValue ("flip" + juce::String (i));
        heat[i].store (0.0f);
    }
}

juce::AudioProcessorValueTreeState::ParameterLayout PraiseTuneAudioProcessor::createParameterLayout()
{
    using namespace juce;
    AudioProcessorValueTreeState::ParameterLayout layout;

    layout.add (std::make_unique<AudioParameterChoice> (
        ParameterID { "key", 1 }, "Key",
        StringArray { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" }, 0));

    layout.add (std::make_unique<AudioParameterChoice> (
        ParameterID { "scale", 1 }, "Scale",
        StringArray { "Chromatic", "Major", "Minor", "Harmonic Minor",
                      "Major Pentatonic", "Minor Pentatonic", "Blues" }, 0));

    NormalisableRange<float> retuneRange (0.0f, 400.0f, 1.0f);
    retuneRange.setSkewForCentre (50.0f);
    layout.add (std::make_unique<AudioParameterFloat> (
        ParameterID { "retune", 1 }, "Retune Speed", retuneRange, 20.0f,
        AudioParameterFloatAttributes().withLabel ("ms")));

    layout.add (std::make_unique<AudioParameterFloat> (
        ParameterID { "stabilizer", 1 }, "Note Stabilizer",
        NormalisableRange<float> (0.0f, 100.0f, 1.0f), 12.0f,
        AudioParameterFloatAttributes().withLabel ("%")));

    static const char* noteNames[] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
    for (int i = 0; i < 12; ++i)
        layout.add (std::make_unique<AudioParameterBool> (
            ParameterID { "flip" + String (i), 1 }, String ("Toggle ") + noteNames[i], false));

    layout.add (std::make_unique<AudioParameterFloat> (
        ParameterID { "amount", 1 }, "Amount",
        NormalisableRange<float> (0.0f, 100.0f, 1.0f), 100.0f,
        AudioParameterFloatAttributes().withLabel ("%")));

    layout.add (std::make_unique<AudioParameterFloat> (
        ParameterID { "transpose", 1 }, "Transpose",
        NormalisableRange<float> (-12.0f, 12.0f, 1.0f), 0.0f,
        AudioParameterFloatAttributes().withLabel ("st")));

    layout.add (std::make_unique<AudioParameterFloat> (
        ParameterID { "mix", 1 }, "Mix",
        NormalisableRange<float> (0.0f, 100.0f, 1.0f), 100.0f,
        AudioParameterFloatAttributes().withLabel ("%")));

    return layout;
}

void PraiseTuneAudioProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    currentSampleRate = sampleRate;
    corrector.prepare (sampleRate);
    monoBuffer.setSize (1, juce::jmax (samplesPerBlock, 512), false, true, false);
    setLatencySamples (corrector.getLatencySamples());
}

bool PraiseTuneAudioProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto out = layouts.getMainOutputChannelSet();
    if (out != juce::AudioChannelSet::mono() && out != juce::AudioChannelSet::stereo())
        return false;
    return layouts.getMainInputChannelSet() == out;
}

void PraiseTuneAudioProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;

    const int numIn  = getTotalNumInputChannels();
    const int numOut = getTotalNumOutputChannels();
    const int numSamples = buffer.getNumSamples();

    for (int ch = numIn; ch < numOut; ++ch)
        buffer.clear (ch, 0, numSamples);

    if (numIn == 0 || numSamples == 0)
        return;

    praisetune::PitchCorrector::Params p;
    bool preset[12];
    praisetune::buildNoteMask (juce::jlimit (0, 11, (int) keyParam->load()),
                               (praisetune::Scale) juce::jlimit (0, (int) praisetune::Scale::NumScales - 1, (int) scaleParam->load()),
                               preset);
    for (int i = 0; i < 12; ++i)
        p.noteOn[i] = preset[i] != (flipParams[i]->load() > 0.5f);   // keyboard clicks flip the preset
    p.stabilizer = stabParam->load() * 0.005f;
    p.retuneMs  = retuneParam->load();
    p.amount    = amountParam->load() * 0.01f;
    p.transpose = transposeParam->load();
    p.mix       = mixParam->load() * 0.01f;
    corrector.setParams (p);

    // Process as mono (vocals) in chunks that fit the pre-allocated buffer,
    // then write the result to every output channel.
    const int chunkMax = monoBuffer.getNumSamples();
    const float gain = 1.0f / (float) numIn;
    float* mono = monoBuffer.getWritePointer (0);

    for (int start = 0; start < numSamples; start += chunkMax)
    {
        const int n = juce::jmin (chunkMax, numSamples - start);

        juce::FloatVectorOperations::copyWithMultiply (mono, buffer.getReadPointer (0, start), gain, n);
        for (int ch = 1; ch < numIn; ++ch)
            juce::FloatVectorOperations::addWithMultiply (mono, buffer.getReadPointer (ch, start), gain, n);

        corrector.process (mono, n);

        for (int ch = 0; ch < numOut; ++ch)
            juce::FloatVectorOperations::copy (buffer.getWritePointer (ch, start), mono, n);
    }

    // heat map: decays over ~6 s, grows while a pitch class is being sung
    {
        const float decay = std::exp (-(float) numSamples / (float) (currentSampleRate * 6.0));
        const int t = corrector.getTargetNote();
        for (int i = 0; i < 12; ++i)
            heat[i].store (heat[i].load() * decay);
        if (t >= 0)
        {
            const int pc = (t % 12 + 12) % 12;
            heat[pc].store (heat[pc].load() + (float) numSamples / (float) currentSampleRate);
        }
    }

    detectedHz.store   (corrector.getDetectedHz());
    detectedMidi.store (corrector.getDetectedMidi());
    targetNote.store   (corrector.getTargetNote());
    currentShift.store (corrector.getCurrentShift());
}

juce::AudioProcessorEditor* PraiseTuneAudioProcessor::createEditor()
{
    return new PraiseTuneAudioProcessorEditor (*this);
}

void PraiseTuneAudioProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    if (auto xml = apvts.copyState().createXml())
        copyXmlToBinary (*xml, destData);
}

void PraiseTuneAudioProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    if (auto xml = getXmlFromBinary (data, sizeInBytes))
        if (xml->hasTagName (apvts.state.getType()))
            apvts.replaceState (juce::ValueTree::fromXml (*xml));
}

// This creates new instances of the plugin.
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new PraiseTuneAudioProcessor();
}
