#include <juce_audio_utils/juce_audio_utils.h>
#include "Radio.h"

struct Station { juce::AudioBuffer<float> audio; double rate = 44100.0; };

class RadioProcessor : public juce::AudioProcessor
{
public:
    RadioProcessor()
        : AudioProcessor (BusesProperties().withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
          apvts (*this, nullptr, "state", layout())
    {
        formats.registerBasicFormats();
    }

    static juce::AudioProcessorValueTreeState::ParameterLayout layout()
    {
        using P = juce::AudioParameterFloat;
        auto mhz = juce::AudioParameterFloatAttributes().withStringFromValueFunction (
            [] (float v, int) { return juce::String (88.0f + 20.0f * v, 1) + " MHz"; });
        const juce::NormalisableRange<float> unit (0.0f, 1.0f);
        return { std::make_unique<P> (juce::ParameterID { "dial", 1 }, "Tuning", unit, 0.0625f, mhz),
                 std::make_unique<P> (juce::ParameterID { "antenna", 1 }, "Antenna", unit, 0.8f),
                 std::make_unique<P> (juce::ParameterID { "volume", 1 }, "Volume", unit, 0.7f),
                 std::make_unique<P> (juce::ParameterID { "wear", 1 }, "Speaker Wear", unit, 0.5f),
                 std::make_unique<P> (juce::ParameterID { "distance", 1 }, "Mic Distance", unit, 0.2f) };
    }

    void prepareToPlay (double sampleRate, int) override
    {
        engine.prepare (sampleRate);
        smoothed = apvts.getRawParameterValue ("dial")->load();
        seconds = 0.0;
    }
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout& l) const override
    {
        return l.getMainOutputChannelSet() == juce::AudioChannelSet::stereo();
    }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi) override
    {
        juce::ScopedNoDenormals noDenormals;

        // Mod wheel (CC1) turns the tuning dial.
        for (const auto metadata : midi)
        {
            const auto m = metadata.getMessage();
            if (m.isControllerOfType (1))
                apvts.getParameter ("dial")->setValueNotifyingHost (m.getControllerValue() / 127.0f);
        }

        const float target = apvts.getRawParameterValue ("dial")->load();
        const float antenna = apvts.getRawParameterValue ("antenna")->load();
        const float volume = apvts.getRawParameterValue ("volume")->load();
        const float wear = apvts.getRawParameterValue ("wear")->load();
        const float distance = apvts.getRawParameterValue ("distance")->load();
        const double sr = getSampleRate();
        const float glide = 1.0f - (float) std::exp (-1.0 / (0.04 * sr));

        buffer.clear();
        auto* left = buffer.getWritePointer (0);
        auto* right = buffer.getWritePointer (1);

        const juce::SpinLock::ScopedTryLockType lock (stationLock);

        for (int i = 0; i < buffer.getNumSamples(); ++i)
        {
            smoothed += glide * (target - smoothed);
            const int near = fm::nearestStation (smoothed);
            const float d = (smoothed - fm::stationPosition (near)) * fm::kStations;
            const int next = near + (d >= 0.0f ? 1 : -1);
            fm::Source src[2];

            for (int k = 0; k < 2; ++k)
            {
                const int n = k == 0 ? near : next;
                if (! lock.isLocked() || n < 0 || n >= fm::kStations) continue;
                const auto* s = stations[(size_t) n].get();
                if (s == nullptr) continue;

                // Every station is "on air" all the time: position follows one shared clock.
                const int len = s->audio.getNumSamples();
                const double pos = std::fmod (seconds * s->rate, (double) len);
                const int a = (int) pos, b = (a + 1) % len;
                const float frac = (float) (pos - a);
                const int rc = s->audio.getNumChannels() > 1 ? 1 : 0;
                src[k].index = n;
                src[k].present = true;
                src[k].l = s->audio.getSample (0, a) + frac * (s->audio.getSample (0, b) - s->audio.getSample (0, a));
                src[k].r = s->audio.getSample (rc, a) + frac * (s->audio.getSample (rc, b) - s->audio.getSample (rc, a));
                src[k].hz = ((float) (n - near) - d) * fm::kSpacingHz;
            }

            left[i] = right[i] = engine.process (src, antenna, volume, wear, distance);
            seconds += 1.0 / sr;
        }
    }

    bool load (int index, const juce::File& file)
    {
        std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file));
        if (reader == nullptr || reader->lengthInSamples < 2 || reader->sampleRate <= 0)
            return false;

        const int length = (int) juce::jmin (reader->lengthInSamples, (juce::int64) (reader->sampleRate * 600)); // 10 min max
        auto station = std::make_shared<Station>();
        station->rate = reader->sampleRate;
        station->audio.setSize (juce::jmin (2, (int) reader->numChannels), length);
        reader->read (&station->audio, 0, length, 0, true, true);

        {
            const juce::SpinLock::ScopedLockType lock (stationLock);
            stations[(size_t) index].swap (station);
        }
        const juce::ScopedLock info (infoLock);
        paths[(size_t) index] = file.getFullPathName();
        loaded[(size_t) index] = true;
        return true; // the old audio is freed here, outside the audio lock
    }

    juce::String stationName (int i)
    {
        const juce::ScopedLock info (infoLock);
        if (paths[(size_t) i].isEmpty()) return "Drop a WAV here";
        const auto name = juce::File (paths[(size_t) i]).getFileNameWithoutExtension();
        return loaded[(size_t) i] ? name : "Missing: " + name;
    }

    void getStateInformation (juce::MemoryBlock& dest) override
    {
        auto state = apvts.copyState();
        {
            const juce::ScopedLock info (infoLock);
            for (int i = 0; i < fm::kStations; ++i)
                state.setProperty ("file" + juce::String (i), paths[(size_t) i], nullptr);
        }
        if (auto xml = state.createXml())
            copyXmlToBinary (*xml, dest);
    }

    void setStateInformation (const void* data, int size) override
    {
        auto xml = getXmlFromBinary (data, size);
        if (xml == nullptr) return;
        auto state = juce::ValueTree::fromXml (*xml);
        apvts.replaceState (state);

        for (int i = 0; i < fm::kStations; ++i)
        {
            const auto path = state.getProperty ("file" + juce::String (i)).toString();
            if (path.isNotEmpty() && load (i, juce::File (path)))
                continue;

            std::shared_ptr<Station> old;
            {
                const juce::SpinLock::ScopedLockType lock (stationLock);
                stations[(size_t) i].swap (old);
            }
            const juce::ScopedLock info (infoLock);
            paths[(size_t) i] = path;
            loaded[(size_t) i] = false;
        }
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "FM Radio"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    juce::AudioProcessorValueTreeState apvts;

private:
    juce::AudioFormatManager formats;
    std::array<std::shared_ptr<Station>, fm::kStations> stations;
    std::array<juce::String, fm::kStations> paths;
    std::array<bool, fm::kStations> loaded {};
    juce::SpinLock stationLock;
    juce::CriticalSection infoLock;
    fm::Engine engine;
    float smoothed = 0.0625f;
    double seconds = 0.0;
};

class RadioEditor : public juce::AudioProcessorEditor,
                    public juce::FileDragAndDropTarget,
                    private juce::Timer
{
public:
    explicit RadioEditor (RadioProcessor& p) : AudioProcessorEditor (p), radio (p)
    {
        const char* ids[] = { "dial", "antenna", "volume", "wear", "distance" };
        const char* names[] = { "TUNING", "ANTENNA", "VOLUME", "WEAR", "MIC DISTANCE" };
        for (int k = 0; k < 5; ++k)
        {
            auto& s = knobs[k];
            s.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
            s.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 90, 18);
            s.setColour (juce::Slider::rotarySliderFillColourId, juce::Colour (0xffe8a33d));
            s.setColour (juce::Slider::thumbColourId, juce::Colour (0xfff6e7c8));
            addAndMakeVisible (s);
            attachments[k] = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment> (p.apvts, ids[k], s);
            labels[k].setText (names[k], juce::dontSendNotification);
            labels[k].setJustificationType (juce::Justification::centred);
            addAndMakeVisible (labels[k]);
        }
        for (int i = 0; i < fm::kStations; ++i)
        {
            addAndMakeVisible (slots[i]);
            slots[i].onClick = [this, i] { choose (i); };
        }
        setSize (640, 430);
        startTimerHz (30);
    }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff2b1d16));
        const auto glass = scaleArea();
        g.setColour (juce::Colour (0xfff6e7c8));
        g.fillRoundedRectangle (glass.toFloat(), 8.0f);

        g.setColour (juce::Colour (0xff3a2a20));
        g.setFont (juce::FontOptions (13.0f));
        for (int i = 0; i < fm::kStations; ++i)
        {
            const float pos = fm::stationPosition (i);
            const int x = glass.getX() + juce::roundToInt (pos * glass.getWidth());
            g.drawVerticalLine (x, (float) glass.getY() + 30, (float) glass.getBottom() - 12);
            g.drawText (juce::String (88.0f + 20.0f * pos, 1), x - 30, glass.getY() + 8, 60, 18, juce::Justification::centred);
        }

        const float dial = radio.apvts.getRawParameterValue ("dial")->load();
        g.setColour (juce::Colour (0xffc0392b));
        g.fillRect ((float) glass.getX() + dial * glass.getWidth() - 1.5f, (float) glass.getY() + 4, 3.0f, (float) glass.getHeight() - 8);

        g.setColour (juce::Colour (0xffe8a33d).withAlpha (0.15f + 0.85f * fm::tuningLamp (dial)));
        g.fillEllipse ((float) getWidth() - 34, 14, 14, 14);
        g.setColour (juce::Colour (0xfff6e7c8));
        g.setFont (juce::FontOptions (18.0f));
        g.drawText ("FM RADIO", 20, 10, 200, 24, juce::Justification::centredLeft);
    }

    void resized() override
    {
        const int xs[] = { 240, 20, 520, 410, 130 };
        for (int k = 0; k < 5; ++k)
        {
            const int w = k == 0 ? 160 : 100;
            labels[k].setBounds (xs[k], 140, w, 18);
            knobs[k].setBounds (xs[k], 158, w, k == 0 ? 120 : 100);
        }
        for (int i = 0; i < fm::kStations; ++i)
            slots[i].setBounds (20 + (i % 2) * 305, 290 + (i / 2) * 33, 295, 28);
    }

    bool isInterestedInFileDrag (const juce::StringArray&) override { return true; }

    // Drop one file on a slot, or several to fill slots in order.
    void filesDropped (const juce::StringArray& files, int x, int y) override
    {
        int slot = 0;
        for (int i = 0; i < fm::kStations; ++i)
            if (slots[i].getBounds().contains (x, y))
                slot = i;

        auto sorted = files;
        sorted.sortNatural();
        for (const auto& f : sorted)
            if (slot < fm::kStations && radio.load (slot, juce::File (f)))
                ++slot;
    }

private:
    juce::Rectangle<int> scaleArea() const { return { 20, 44, getWidth() - 40, 84 }; }

    void choose (int i)
    {
        chooser = std::make_unique<juce::FileChooser> ("Station " + juce::String (i + 1), juce::File(), "*.wav;*.aif;*.aiff");
        chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                              [this, i] (const juce::FileChooser& fc)
                              {
                                  if (fc.getResult().existsAsFile())
                                      radio.load (i, fc.getResult());
                              });
    }

    void timerCallback() override
    {
        for (int i = 0; i < fm::kStations; ++i)
            slots[i].setButtonText (juce::String (i + 1) + ".  " + radio.stationName (i));
        repaint();
    }

    RadioProcessor& radio;
    juce::Slider knobs[5];
    juce::Label labels[5];
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> attachments[5];
    juce::TextButton slots[fm::kStations];
    std::unique_ptr<juce::FileChooser> chooser;
};

juce::AudioProcessorEditor* RadioProcessor::createEditor() { return new RadioEditor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new RadioProcessor(); }
