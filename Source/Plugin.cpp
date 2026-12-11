#include <JuceHeader.h>
#include <array>
#include <cmath>
#include <random>

namespace {
constexpr int tracks = 6, steps = 16;
constexpr std::array<int, tracks> notes {36, 38, 39, 42, 46, 45};
constexpr std::array<const char*, tracks> names {"Kick", "Snare", "Clap", "Closed Hat", "Open Hat", "Tom"};
constexpr double pi = juce::MathConstants<double>::pi;
}

class BeatForgeProcessor final : public juce::AudioProcessor {
public:
    BeatForgeProcessor() : juce::AudioProcessor(juce::AudioProcessor::BusesProperties().withOutput("Output", juce::AudioChannelSet::stereo(), true)) {
        formats.registerBasicFormats();
        generate(0);
    }
    const juce::String getName() const override { return "BeatForge"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return true; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 1.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}
    bool hasEditor() const override { return true; }
    void prepareToPlay(double sr, int) override {
        sampleRate = sr; lastStep = -1; pendingNoteOffs.clear();
        for (auto& v : voices) v.active = false;
        const juce::ScopedLock sl(lock);
        delayL.assign((size_t)(sr * 2.0) + 1, 0.0f);
        delayR.assign((size_t)(sr * 2.0) + 1, 0.0f);
        delayWrite = 0;
        delayFilterL = delayFilterR = 0.0f;
        flutterPhase = 0.0;
    }
    void releaseResources() override {}
    bool isBusesLayoutSupported(const BusesLayout& l) const override {
        return l.getMainOutputChannelSet() == juce::AudioChannelSet::stereo();
    }
    void processBlock(juce::AudioBuffer<float>& out, juce::MidiBuffer& midi) override {
        juce::ScopedNoDenormals noDenormals;
        out.clear();
        const juce::ScopedLock sl(lock);
        auto* play = getPlayHead();
        juce::AudioPlayHead::PositionInfo pos;
        bool playing = false;
        double bpm = 120.0, ppq = 0.0;
        if (play != nullptr) {
            if (auto p = play->getPosition()) {
                pos = *p;
                playing = p->getIsPlaying();
                bpm = p->getBpm().orFallback(120.0);
                ppq = p->getPpqPosition().orFallback(0.0);
            }
        }
        bpm = juce::jlimit(20.0, 400.0, bpm);
        juce::MidiBuffer incoming;
        incoming.swapWith(midi);
        for (const auto metadata : incoming) {
            auto m = metadata.getMessage();
            if (m.isNoteOn()) for (int t = 0; t < tracks; ++t) if (m.getNoteNumber() == notes[(size_t)t]) trigger(t);
        }
        midi.clear();
        for (auto it = pendingNoteOffs.begin(); it != pendingNoteOffs.end();) {
            if (it->remaining < out.getNumSamples()) {
                midi.addEvent(juce::MidiMessage::noteOff(10, notes[(size_t)it->track]), juce::jmax(0, it->remaining));
                it = pendingNoteOffs.erase(it);
            } else {
                it->remaining -= out.getNumSamples();
                ++it;
            }
        }
        const double ppqPerSample = bpm / (60.0 * sampleRate);
        for (int i = 0; i < out.getNumSamples(); ++i) {
            if (playing) {
                const double beat = ppq + i * ppqPerSample;
                const int absoluteStep = (int)std::floor(beat * 4.0);
                if (absoluteStep != lastStep) {
                    lastStep = absoluteStep;
                    int step = ((absoluteStep % steps) + steps) % steps;
                    for (int t = 0; t < tracks; ++t) {
                        bool on = pattern[(size_t)t][(size_t)step];
                        if (t == 3 || t == 4) {
                            const float probability = variation * (t == 3 ? 0.48f : 0.23f);
                            if (random.nextFloat() < probability) on = !on;
                        }
                        if (on) {
                            trigger(t);
                            midi.addEvent(juce::MidiMessage::noteOn(10, notes[(size_t)t], (juce::uint8)110), i);
                            pendingNoteOffs.push_back({t, juce::jmax(1, (int)(sampleRate * 0.065)) + i - out.getNumSamples()});
                        }
                    }
                }
            } else lastStep = -1;
            double left = 0.0, right = 0.0, hatL = 0.0, hatR = 0.0;
            for (auto& v : voices) {
                if (!v.active) continue;
                const int t = v.track;
                const auto& s = samples[(size_t)t];
                double value = 0.0;
                if (s.getNumSamples() > 0) {
                    const int idx = (int)v.phase;
                    if (idx >= s.getNumSamples()) { v.active = false; continue; }
                    value = s.getSample(0, idx);
                    v.phase += v.increment;
                } else {
                    const double time = v.age / sampleRate;
                    const double env = std::exp(-time * (t == 0 ? 17.0 : t == 4 ? 5.0 : 26.0));
                    const double noise = random.nextFloat() * 2.0 - 1.0;
                    if (t == 0) value = std::sin(2.0 * pi * (55.0 * time + 55.0 * (1.0 - std::exp(-time * 35.0)) / 35.0)) * env;
                    else if (t == 1) value = (noise * 0.75 + std::sin(2.0 * pi * 185.0 * time) * 0.25) * env;
                    else if (t == 2) value = noise * env * (0.7 + 0.3 * std::sin(2.0 * pi * 35.0 * time));
                    else if (t == 3 || t == 4) value = (noise - v.previousNoise * 0.85) * env * 0.42;
                    else value = std::sin(2.0 * pi * (130.0 - 50.0 * time) * time) * env;
                    v.previousNoise = noise;
                }
                const double decaySeconds = juce::jmap((double)decay[(size_t)t], 0.05, 2.0);
                const double envelope = std::exp(-v.age / (sampleRate * decaySeconds));
                const double gain = levels[(size_t)t] * envelope * 0.55;
                const double pan = pans[(size_t)t];
                const double l = value * gain * std::sqrt((1.0 - pan) * 0.5);
                const double r = value * gain * std::sqrt((1.0 + pan) * 0.5);
                left += l; right += r;
                if (t == 3 || t == 4) { hatL += l; hatR += r; }
                ++v.age;
                if (envelope < 0.001 || v.age > sampleRate * 4.0) v.active = false;
            }
            if (!delayL.empty()) {
                const double baseSamples = sampleRate * 60.0 / bpm * (delayDivision == 0 ? 0.25 : delayDivision == 1 ? 0.5 : 0.75);
                flutterPhase += 2.0 * pi * 0.8 / sampleRate;
                if (flutterPhase > 2.0 * pi) flutterPhase -= 2.0 * pi;
                const double wobble = std::sin(flutterPhase) * wow * wow * sampleRate * 0.018;
                const size_t size = delayL.size();
                const size_t offset = (size_t)juce::jlimit(1.0, (double)size - 1.0, baseSamples + wobble);
                const size_t read = (delayWrite + size - offset) % size;
                const float echoL = delayL[read], echoR = delayR[read];
                delayFilterL += (echoL - delayFilterL) * (1.0f - age * 0.975f);
                delayFilterR += (echoR - delayFilterR) * (1.0f - age * 0.975f);
                delayL[delayWrite] = (float)hatL + std::tanh(delayFilterL * (1.0f + age * 4.0f)) * feedback;
                delayR[delayWrite] = (float)hatR + std::tanh(delayFilterR * (1.0f + age * 4.0f)) * feedback;
                delayWrite = (delayWrite + 1) % size;
                left += delayFilterL * echoMix * 2.8f;
                right += delayFilterR * echoMix * 2.8f;
            }
            out.setSample(0, i, (float)std::tanh(left));
            out.setSample(1, i, (float)std::tanh(right));
        }
    }
    void setEchoMix(float v) { const juce::ScopedLock sl(lock); echoMix = juce::jlimit(0.0f, 1.0f, v); }
    void setEchoFeedback(float v) { const juce::ScopedLock sl(lock); feedback = juce::jlimit(0.0f, 0.97f, v); }
    void setEchoAge(float v) { const juce::ScopedLock sl(lock); age = juce::jlimit(0.0f, 1.0f, v); }
    void setEchoWow(float v) { const juce::ScopedLock sl(lock); wow = juce::jlimit(0.0f, 1.0f, v); }
    void setEchoDivision(int v) { const juce::ScopedLock sl(lock); delayDivision = juce::jlimit(0, 2, v); }
    void setCopeland(float amount) { const juce::ScopedLock sl(lock); copeland = juce::jlimit(0.0f, 1.0f, amount); }
    float getCopeland() const { const juce::ScopedLock sl(lock); return copeland; }
    void setVariation(float v) { const juce::ScopedLock sl(lock); variation = juce::jlimit(0.0f, 1.0f, v); }
    float getVariation() const { const juce::ScopedLock sl(lock); return variation; }
    void generate(int style) {
        const juce::ScopedLock sl(lock);
        styleIndex = juce::jlimit(0, 3, style);
        for (auto& row : pattern) row.fill(false);
        for (int s = 0; s < steps; ++s) {
            if (styleIndex == 0) { // Trap: half-time snare
                pattern[0][(size_t)s] = s == 0 || s == 7 || s == 10;
                pattern[1][(size_t)s] = s == 8;
                pattern[2][(size_t)s] = s == 15;
                pattern[4][(size_t)s] = s == 14;
            } else if (styleIndex == 1) { // House: four on the floor
                pattern[0][(size_t)s] = s % 4 == 0;
                pattern[1][(size_t)s] = s == 4 || s == 12;
                pattern[4][(size_t)s] = s % 4 == 2;
            } else if (styleIndex == 2) { // Techno: syncopated low-end and toms
                pattern[0][(size_t)s] = s % 4 == 0 || s == 11;
                pattern[1][(size_t)s] = s == 12;
                pattern[2][(size_t)s] = s == 4;
                pattern[4][(size_t)s] = s == 6 || s == 14;
                pattern[5][(size_t)s] = s == 7 || s == 15;
            } else { // Boom bap: broken kick and snare
                pattern[0][(size_t)s] = s == 0 || s == 6 || s == 10 || s == 15;
                pattern[1][(size_t)s] = s == 4 || s == 12;
                pattern[2][(size_t)s] = s == 11;
                pattern[4][(size_t)s] = s == 15;
            }
            // Phil Rudd end: eighth-note hats, never sixteenths.
            pattern[3][(size_t)s] = s % 2 == 0;
            if (copeland > 0.01f && s % 2 != 0 && random.nextFloat() < copeland * 0.85f)
                pattern[3][(size_t)s] = true;
            if (copeland > 0.4f && s % 4 == 2 && random.nextFloat() < copeland * 0.35f)
                pattern[4][(size_t)s] = true;
        }
    }
    void toggle(int track, int step) {
        const juce::ScopedLock sl(lock);
        pattern[(size_t)track][(size_t)step] = !pattern[(size_t)track][(size_t)step];
    }
    bool getStep(int track, int step) const {
        const juce::ScopedLock sl(lock);
        return pattern[(size_t)track][(size_t)step];
    }
    void setLevel(int t, float v) { const juce::ScopedLock sl(lock); levels[(size_t)t] = v; }
    void setDecay(int t, float v) { const juce::ScopedLock sl(lock); decay[(size_t)t] = v; }
    void setPan(int t, float v) { const juce::ScopedLock sl(lock); pans[(size_t)t] = v; }
    float getLevel(int t) const { return levels[(size_t)t]; }
    float getDecay(int t) const { return decay[(size_t)t]; }
    float getPan(int t) const { return pans[(size_t)t]; }
    bool loadSample(int t, const juce::File& file) {
        std::unique_ptr<juce::AudioFormatReader> reader(formats.createReaderFor(file));
        if (!reader || reader->lengthInSamples <= 0 || reader->lengthInSamples > 44100 * 60) return false;
        juce::AudioBuffer<float> data(1, (int)reader->lengthInSamples);
        juce::AudioBuffer<float> temp((int)reader->numChannels, (int)reader->lengthInSamples);
        reader->read(&temp, 0, temp.getNumSamples(), 0, true, true);
        for (int i = 0; i < data.getNumSamples(); ++i) {
            float sum = 0;
            for (int c = 0; c < temp.getNumChannels(); ++c) sum += temp.getSample(c, i);
            data.setSample(0, i, sum / (float)temp.getNumChannels());
        }
        const juce::ScopedLock sl(lock);
        samples[(size_t)t] = std::move(data);
        sampleRates[(size_t)t] = reader->sampleRate;
        samplePaths[(size_t)t] = file.getFullPathName();
        return true;
    }
    bool exportMidi(const juce::File& file) {
        juce::MidiMessageSequence seq;
        {
            const juce::ScopedLock sl(lock);
            for (int t = 0; t < tracks; ++t) for (int s = 0; s < steps; ++s) if (pattern[(size_t)t][(size_t)s]) {
                const double tick = s * 120.0;
                seq.addEvent(juce::MidiMessage::noteOn(10, notes[(size_t)t], (juce::uint8)110), tick);
                seq.addEvent(juce::MidiMessage::noteOff(10, notes[(size_t)t]), tick + 60.0);
            }
        }
        seq.updateMatchedPairs();
        juce::MidiFile mf;
        mf.setTicksPerQuarterNote(480);
        mf.addTrack(seq);
        auto stream = file.createOutputStream();
        return stream != nullptr && mf.writeTo(*stream);
    }
    void getStateInformation(juce::MemoryBlock& dest) override {
        juce::ValueTree root("BeatForge");
        const juce::ScopedLock sl(lock);
        root.setProperty("style", styleIndex, nullptr);
        root.setProperty("copeland", copeland, nullptr);
        root.setProperty("variation", variation, nullptr);
        root.setProperty("echoMix", echoMix, nullptr);
        root.setProperty("feedback", feedback, nullptr);
        root.setProperty("age", age, nullptr);
        root.setProperty("wow", wow, nullptr);
        root.setProperty("delayDivision", delayDivision, nullptr);
        for (int t = 0; t < tracks; ++t) {
            juce::ValueTree lane("Lane");
            lane.setProperty("level", levels[(size_t)t], nullptr);
            lane.setProperty("decay", decay[(size_t)t], nullptr);
            lane.setProperty("pan", pans[(size_t)t], nullptr);
            lane.setProperty("sample", samplePaths[(size_t)t], nullptr);
            juce::String bits;
            for (bool b : pattern[(size_t)t]) bits += b ? "1" : "0";
            lane.setProperty("pattern", bits, nullptr);
            root.addChild(lane, -1, nullptr);
        }
        juce::MemoryOutputStream stream(dest, false);
        root.writeToStream(stream);
    }
    void setStateInformation(const void* data, int size) override {
        auto tree = juce::ValueTree::readFromData(data, (size_t)size);
        if (!tree.isValid() || tree.getType() != juce::Identifier("BeatForge")) return;
        const juce::ScopedLock sl(lock);
        styleIndex = (int)tree.getProperty("style", 0);
        copeland = (float)tree.getProperty("copeland", 0.0);
        variation = (float)tree.getProperty("variation", 0.0);
        echoMix = (float)tree.getProperty("echoMix", 0.3);
        feedback = (float)tree.getProperty("feedback", 0.4);
        age = (float)tree.getProperty("age", 0.5);
        wow = (float)tree.getProperty("wow", 0.2);
        delayDivision = (int)tree.getProperty("delayDivision", 1);
        for (int t = 0; t < juce::jmin(tracks, tree.getNumChildren()); ++t) {
            auto lane = tree.getChild(t);
            levels[(size_t)t] = (float)lane.getProperty("level", 0.8);
            decay[(size_t)t] = (float)lane.getProperty("decay", 0.5);
            pans[(size_t)t] = (float)lane.getProperty("pan", 0.0);
            auto bits = lane.getProperty("pattern").toString();
            for (int s = 0; s < steps && s < bits.length(); ++s) pattern[(size_t)t][(size_t)s] = bits[s] == '1';
            // Sample paths are restored below by the message thread, never read audio files in processBlock.
            samplePaths[(size_t)t] = lane.getProperty("sample").toString();
        }
    }
    juce::AudioProcessorEditor* createEditor() override;
    int styleIndex = 0;
private:
    struct Voice { bool active = false; int track = 0; double phase = 0, increment = 1, age = 0, previousNoise = 0; };
    void trigger(int t) {
        Voice& v = voices[nextVoice++ % voices.size()];
        v = {};
        v.active = true; v.track = t;
        v.increment = sampleRates[(size_t)t] / sampleRate;
    }
    struct PendingNoteOff { int track; int remaining; };
    std::vector<PendingNoteOff> pendingNoteOffs;
    mutable juce::CriticalSection lock;
    std::array<std::array<bool, steps>, tracks> pattern {};
    std::array<float, tracks> levels {0.9f,0.8f,0.65f,0.6f,0.5f,0.7f};
    std::array<float, tracks> decay {0.55f,0.35f,0.25f,0.15f,0.65f,0.4f};
    std::array<float, tracks> pans {};
    std::array<juce::AudioBuffer<float>, tracks> samples;
    std::array<double, tracks> sampleRates {44100,44100,44100,44100,44100,44100};
    std::array<juce::String, tracks> samplePaths;
    std::array<Voice, 32> voices {};
    size_t nextVoice = 0;
    float copeland = 0.0f, variation = 0.0f, echoMix = 0.3f, feedback = 0.4f, age = 0.5f, wow = 0.2f;
    int delayDivision = 1;
    std::vector<float> delayL, delayR;
    size_t delayWrite = 0;
    float delayFilterL = 0.0f, delayFilterR = 0.0f;
    double flutterPhase = 0.0;
    double sampleRate = 44100;
    int lastStep = -1;
    juce::Random random;
    juce::AudioFormatManager formats;
};

class BeatForgeEditor final : public juce::AudioProcessorEditor {
public:
    explicit BeatForgeEditor(BeatForgeProcessor& p) : juce::AudioProcessorEditor(p), beatProcessor(p) {
        setSize(980, 585);
        addAndMakeVisible(title);
        title.setText("BEATFORGE HYBRID", juce::dontSendNotification);
        title.setFont(juce::Font(juce::FontOptions(27.0f, juce::Font::bold)));
        title.setColour(juce::Label::textColourId, juce::Colours::orange);
        addAndMakeVisible(style);
        style.addItemList({"Trap", "House", "Techno", "Boom Bap"}, 1);
        style.setSelectedId(beatProcessor.styleIndex + 1, juce::dontSendNotification);
        style.onChange = [this] { beatProcessor.generate(style.getSelectedId() - 1); refresh(); };
        addAndMakeVisible(generate);
        generate.setButtonText("GENERATE");
        generate.onClick = [this] { beatProcessor.generate(style.getSelectedId() - 1); refresh(); };
        addAndMakeVisible(copelandLabel);
        copelandLabel.setText("PHIL RUDD  ←  HAT GROOVE  →  STEWART COPELAND", juce::dontSendNotification);
        copelandLabel.setColour(juce::Label::textColourId, juce::Colours::orange);
        addAndMakeVisible(copelandKnob);
        copelandKnob.setSliderStyle(juce::Slider::LinearHorizontal);
        copelandKnob.setTextBoxStyle(juce::Slider::NoTextBox, false, 0, 0);
        copelandKnob.setRange(0.0, 1.0, 0.01);
        copelandKnob.setValue(beatProcessor.getCopeland(), juce::dontSendNotification);
        copelandKnob.onValueChange = [this] {
            beatProcessor.setCopeland((float)copelandKnob.getValue());
            beatProcessor.setEchoMix((float)(0.05 + copelandKnob.getValue() * 0.45));
            beatProcessor.setEchoFeedback((float)(0.15 + copelandKnob.getValue() * 0.45));
            beatProcessor.generate(style.getSelectedId() - 1);
            refresh();
        };
        addAndMakeVisible(echoLabel);
        echoLabel.setText("HAT TAPE ECHO", juce::dontSendNotification);
        echoLabel.setColour(juce::Label::textColourId, juce::Colours::orange);
        setupSlider(mixKnob, 0.3, 0.0, 1.0, [this](double v){ beatProcessor.setEchoMix((float)v); });
        setupSlider(feedbackKnob, 0.4, 0.0, 0.85, [this](double v){ beatProcessor.setEchoFeedback((float)v); });
        setupSlider(ageKnob, 0.5, 0.0, 1.0, [this](double v){ beatProcessor.setEchoAge((float)v); });
        setupSlider(wowKnob, 0.2, 0.0, 1.0, [this](double v){ beatProcessor.setEchoWow((float)v); });
        addAndMakeVisible(division);
        division.addItemList({"1/16", "1/8", "Dotted 1/8"}, 1);
        division.setSelectedId(2, juce::dontSendNotification);
        division.onChange = [this]{ beatProcessor.setEchoDivision(division.getSelectedId() - 1); };
        addAndMakeVisible(exportButton);
        exportButton.setButtonText("EXPORT MIDI");
        exportButton.onClick = [this] {
            chooser = std::make_unique<juce::FileChooser>("Export MIDI", juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile("BeatForge.mid"), "*.mid");
            chooser->launchAsync(juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles | juce::FileBrowserComponent::warnAboutOverwriting,
                [this](const juce::FileChooser& fc) { auto f = fc.getResult(); if (f != juce::File()) beatProcessor.exportMidi(f.withFileExtension(".mid")); });
        };
        for (int t = 0; t < tracks; ++t) {
            auto& lane = lanes[(size_t)t];
            addAndMakeVisible(lane.name);
            lane.name.setText(names[(size_t)t], juce::dontSendNotification);
            lane.name.setColour(juce::Label::textColourId, juce::Colours::white);
            addAndMakeVisible(lane.load);
            lane.load.setButtonText("LOAD");
            lane.load.onClick = [this, t] {
                chooser = std::make_unique<juce::FileChooser>("Load WAV or AIFF", juce::File(), "*.wav;*.aif;*.aiff");
                chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                    [this, t](const juce::FileChooser& fc) { auto f = fc.getResult(); if (f != juce::File()) beatProcessor.loadSample(t, f); });
            };
            for (int s = 0; s < steps; ++s) {
                auto& b = lane.buttons[(size_t)s];
                addAndMakeVisible(b);
                b.setClickingTogglesState(false);
                b.onClick = [this, t, s] { beatProcessor.toggle(t, s); refresh(); };
            }
            setupSlider(lane.volume, beatProcessor.getLevel(t), 0.0, 1.5, [this,t](double v){ beatProcessor.setLevel(t,(float)v); });
            setupSlider(lane.decay, beatProcessor.getDecay(t), 0.0, 1.0, [this,t](double v){ beatProcessor.setDecay(t,(float)v); });
            setupSlider(lane.pan, beatProcessor.getPan(t), -1.0, 1.0, [this,t](double v){ beatProcessor.setPan(t,(float)v); });
        }
        refresh();
    }
    void paint(juce::Graphics& g) override {
        g.fillAll(juce::Colour(0xff171b24));
        g.setColour(juce::Colours::grey);
        g.setFont(12.0f);
        g.drawText("VOL", 764, 92, 48, 20, juce::Justification::centred);
        g.drawText("DECAY", 820, 92, 58, 20, juce::Justification::centred);
        g.drawText("PAN", 886, 92, 48, 20, juce::Justification::centred);
        g.drawText("MIX", 350, 78, 45, 20, juce::Justification::centred);
        g.drawText("FEEDBACK", 408, 78, 75, 20, juce::Justification::centred);
        g.drawText("AGE", 492, 78, 45, 20, juce::Justification::centred);
        g.drawText("WOW", 550, 78, 45, 20, juce::Justification::centred);
        g.drawText("Press play in Ableton. Load WAV/AIFF or use built-in drums. Tape echo processes hats only.", 22, 535, 920, 25, juce::Justification::left);
    }
    void resized() override {
        title.setBounds(22, 18, 330, 45);
        copelandLabel.setBounds(20, 67, 315, 22);
        copelandKnob.setBounds(20, 91, 310, 28);
        echoLabel.setBounds(232, 72, 120, 28);
        mixKnob.setBounds(350, 98, 45, 32);
        feedbackKnob.setBounds(424, 98, 45, 32);
        ageKnob.setBounds(492, 98, 45, 32);
        wowKnob.setBounds(550, 98, 45, 32);
        division.setBounds(610, 85, 125, 28);
        style.setBounds(430, 25, 145, 30);
        generate.setBounds(595, 25, 150, 30);
        exportButton.setBounds(765, 25, 175, 30);
        for (int t = 0; t < tracks; ++t) {
            const int y = 154 + t * 58;
            auto& lane = lanes[(size_t)t];
            lane.name.setBounds(20, y, 92, 32);
            for (int s = 0; s < steps; ++s) lane.buttons[(size_t)s].setBounds(118 + s * 38, y + 3, 32, 29);
            lane.volume.setBounds(756, y, 56, 32);
            lane.decay.setBounds(816, y, 56, 32);
            lane.pan.setBounds(876, y, 56, 32);
            lane.load.setBounds(936, y, 42, 30);
        }
    }
private:
    struct Lane {
        juce::Label name;
        juce::TextButton load;
        std::array<juce::TextButton, steps> buttons;
        juce::Slider volume, decay, pan;
    };
    void setupSlider(juce::Slider& slider, double value, double min, double max, std::function<void(double)> fn) {
        addAndMakeVisible(slider);
        slider.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
        slider.setTextBoxStyle(juce::Slider::NoTextBox, false, 0, 0);
        slider.setRange(min, max, 0.01);
        slider.setValue(value, juce::dontSendNotification);
        slider.onValueChange = [&slider, fn] { fn(slider.getValue()); };
    }
    void refresh() {
        for (int t = 0; t < tracks; ++t) for (int s = 0; s < steps; ++s) {
            auto& b = lanes[(size_t)t].buttons[(size_t)s];
            bool on = beatProcessor.getStep(t, s);
            b.setButtonText(on ? "●" : "·");
            b.setColour(juce::TextButton::buttonColourId, on ? juce::Colour(0xffe98a38) : juce::Colour(0xff343b48));
            b.setColour(juce::TextButton::textColourOffId, on ? juce::Colours::black : juce::Colours::lightgrey);
        }
    }
    BeatForgeProcessor& beatProcessor;
    juce::Label title, copelandLabel, echoLabel;
    juce::Slider mixKnob, feedbackKnob, ageKnob, wowKnob;
    juce::ComboBox division;
    juce::Slider copelandKnob;
    juce::ComboBox style;
    juce::TextButton generate, exportButton;
    std::array<Lane, tracks> lanes;
    std::unique_ptr<juce::FileChooser> chooser;
};
juce::AudioProcessorEditor* BeatForgeProcessor::createEditor() { return new BeatForgeEditor(*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new BeatForgeProcessor(); }
