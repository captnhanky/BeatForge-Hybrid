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
        sampleRate = sr; lastStep = -1; pendingNoteOffs.clear(); bursts.clear(); playStep.store(-1);
        for (auto& v : voices) v.active = false;
        const juce::ScopedLock sl(lock);
        delayL.assign((size_t)(sr * 2.0) + 1, 0.0f);
        delayR.assign((size_t)(sr * 2.0) + 1, 0.0f);
        delayWrite = 0;
        delayFilterL = delayFilterR = 0.0f;
        flutterPhase = 0.0;
        flangeBuffer.assign((size_t)(sr * 0.05) + 1, 0.0f);
        flangeWrite = 0; phaseState = 0.0f;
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
        auto emit = [&](int t, int at, bool accent) {
            // Three independent dynamics controls. Randomness is sampled per hit
            // and applied to both the internal voice and the outgoing MIDI velocity.
            const float randomSigned = random.nextFloat() * 2.0f - 1.0f;
            // All three knobs at zero = identical velocity for every hit,
            // regardless of the accent markers or generated hat ornaments.
            // Accent Level is an ADDITIONAL boost, not an absolute level.
            const float base = 1.0f;
            const float velocity = accent
                ? base * (1.0f + accentLevel) * (1.0f + randomSigned * accentVariation)
                : base * (1.0f + randomSigned * normalVariation);
            const float gain = juce::jlimit(0.08f, 1.6f, velocity);
            trigger(t, gain);
            const int midiVelocity = juce::jlimit(1, 127, juce::roundToInt(gain * 100.0f));
            midi.addEvent(juce::MidiMessage::noteOn(10, notes[(size_t)t],
                          (juce::uint8)midiVelocity), at);
            const int offAt = at + juce::jmax(1, (int)(sampleRate * 0.045));
            if (offAt < out.getNumSamples())
                midi.addEvent(juce::MidiMessage::noteOff(10, notes[(size_t)t]), offAt);
            else
                pendingNoteOffs.push_back({t, offAt - out.getNumSamples()});
        };
        // Scheduled ornaments may cross audio-buffer boundaries.
        for (auto it = bursts.begin(); it != bursts.end();) {
            if (it->remaining < out.getNumSamples()) {
                emit(it->track, juce::jmax(0, it->remaining), it->accent);
                it = bursts.erase(it);
            } else {
                it->remaining -= out.getNumSamples();
                ++it;
            }
        }
        auto schedule = [&](int t, int at, bool accent) {
            if (at < out.getNumSamples()) emit(t, at, accent);
            else bursts.push_back({t, at - out.getNumSamples(), accent});
        };
        for (int i = 0; i < out.getNumSamples(); ++i) {
            if (playing) {
                const double beat = ppq + i * ppqPerSample;
                const int absoluteStep = (int)std::floor(beat * 4.0);
                if (absoluteStep != lastStep) {
                    lastStep = absoluteStep;
                    playStep.store(((absoluteStep % steps) + steps) % steps);
                    int step = ((absoluteStep % steps) + steps) % steps;
                    const int sixteenth = juce::jmax(2, (int)std::round(sampleRate * 60.0 / bpm / 4.0));
                    bool openHatTriggered = false;
                    for (int t = 0; t < tracks; ++t) {
                        bool on = pattern[(size_t)t][(size_t)step];
                        const bool isHat = t == 3 || t == 4;
                        bool accented = accents[(size_t)t][(size_t)step];
                        if (isHat && variation > 0.0f) {
                            // Left end: occasional extra eighth-note hit/accent.
                            // Right end: stronger syncopation and short rolls.
                            if (!on && random.nextFloat() < variation * (t == 3 ? 0.24f : 0.08f))
                                on = (copeland > 0.4f || step % 2 == 0);
                            if (on && random.nextFloat() < variation * 0.45f)
                                accented = true;
                        }
                        if (t == 3 && pattern[4][(size_t)step]) on = false;
                        if (t == 4 && on) openHatTriggered = true;
                        if (on) {
                            if (t == 4) {
                                for (auto& voice : voices)
                                    if (voice.active && voice.track == 3) voice.active = false;
                            } else if (t == 3 && openHatTriggered) {
                                on = false;
                            }
                        }
                        if (on) {
                            emit(t, i, accented);
                            if (t == 3 && copeland > 0.48f && variation > 0.15f
                                && random.nextFloat() < (copeland - 0.48f) * variation * 0.9f) {
                                // 16th triplets (3 per eighth) or 32nd-note bursts.
                                const bool triplet = random.nextBool();
                                const int spacing = juce::jmax(2, triplet ? (sixteenth * 2 / 3) : (sixteenth / 2));
                                const int count = variation > 0.78f && random.nextBool() ? 3 : 2;
                                for (int n = 1; n < count; ++n)
                                    schedule(t, i + n * spacing, n == count - 1);
                            }
                        }
                    }
                }
            } else { lastStep = -1; playStep.store(-1); }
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
                const double gain = levels[(size_t)t] * envelope * 0.55 * v.velocity;
                const double pan = pans[(size_t)t];
                const double l = value * gain * std::sqrt((1.0 - pan) * 0.5);
                const double r = value * gain * std::sqrt((1.0 + pan) * 0.5);
                left += l; right += r;
                if (t == 3 || t == 4) { hatL += l; hatR += r; }
                ++v.age;
                if (envelope < 0.001 || v.age > sampleRate * 4.0) v.active = false;
            }
            // Modulation is on the hats only, before the tape send.
            if (modulationMode != 0 && !flangeBuffer.empty()) {
                const float dryHat = (float)((hatL + hatR) * 0.5);
                flutterPhase += 2.0 * pi * (0.03 + modulationRate * modulationRate * 7.0) / sampleRate;
                if (modulationMode == 1) {
                    const int offset = (int)(sampleRate * (0.002 + 0.004 * (0.5 + 0.5 * std::sin(flutterPhase))));
                    const size_t read = (flangeWrite + flangeBuffer.size() - (size_t)juce::jmin(offset, (int)flangeBuffer.size() - 1)) % flangeBuffer.size();
                    const float wet = flangeBuffer[read];
                    flangeBuffer[flangeWrite] = dryHat + wet * modulationFeedback;
                    flangeWrite = (flangeWrite + 1) % flangeBuffer.size();
                    left += wet * modulationDepth * 0.8f;
                    right += wet * modulationDepth * 0.8f;
                } else {
                    const float coeff = 0.12f + 0.75f * (float)(0.5 + 0.5 * std::sin(flutterPhase));
                    const float wet = -coeff * dryHat + phaseState;
                    phaseState = dryHat + coeff * wet * (0.5f + modulationFeedback);
                    left += wet * modulationDepth * 0.7f;
                    right += wet * modulationDepth * 0.7f;
                }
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
                delayFilterL += (echoL - delayFilterL) * (1.0f - age * 0.88f);
                delayFilterR += (echoR - delayFilterR) * (1.0f - age * 0.88f);
                delayL[delayWrite] = (float)hatL + std::tanh(delayFilterL * (1.0f + age * 1.4f)) * (feedback * feedback * 0.76f);
                delayR[delayWrite] = (float)hatR + std::tanh(delayFilterR * (1.0f + age * 1.4f)) * (feedback * feedback * 0.76f);
                delayWrite = (delayWrite + 1) % size;
                left += delayFilterL * echoMix * 1.35f;
                right += delayFilterR * echoMix * 1.35f;
            }
            out.setSample(0, i, (float)std::tanh(left));
            out.setSample(1, i, (float)std::tanh(right));
        }
    }
    void setEchoMix(float v) { const juce::ScopedLock sl(lock); echoMix = juce::jlimit(0.0f, 1.0f, v); }
    void setEchoFeedback(float v) { const juce::ScopedLock sl(lock); feedback = juce::jlimit(0.0f, 0.90f, v); }
    void setEchoAge(float v) { const juce::ScopedLock sl(lock); age = juce::jlimit(0.0f, 1.0f, v); }
    void setEchoWow(float v) { const juce::ScopedLock sl(lock); wow = juce::jlimit(0.0f, 1.0f, v); }
    void setEchoDivision(int v) { const juce::ScopedLock sl(lock); delayDivision = juce::jlimit(0, 2, v); }
    void setCopeland(float amount) { const juce::ScopedLock sl(lock); copeland = juce::jlimit(0.0f, 1.0f, amount); }
    float getCopeland() const { const juce::ScopedLock sl(lock); return copeland; }
    void setNormalVariation(float v) { const juce::ScopedLock sl(lock); normalVariation = juce::jlimit(0.0f, 1.0f, v); }
    void setAccentLevel(float v) { const juce::ScopedLock sl(lock); accentLevel = juce::jlimit(0.0f, 0.6f, v); }
    void setAccentVariation(float v) { const juce::ScopedLock sl(lock); accentVariation = juce::jlimit(0.0f, 1.0f, v); }
    float getNormalVariation() const { const juce::ScopedLock sl(lock); return normalVariation; }
    float getAccentLevel() const { const juce::ScopedLock sl(lock); return accentLevel; }
    float getAccentVariation() const { const juce::ScopedLock sl(lock); return accentVariation; }
    void setVariation(float v) { const juce::ScopedLock sl(lock); variation = juce::jlimit(0.0f, 1.0f, v); }
    float getVariation() const { const juce::ScopedLock sl(lock); return variation; }
    void setModulationMode(int mode) { const juce::ScopedLock sl(lock); modulationMode = juce::jlimit(0, 2, mode); }
    void setModulationRate(float value) { const juce::ScopedLock sl(lock); modulationRate = juce::jlimit(0.0f, 1.0f, value); }
    void setModulationFeedback(float value) { const juce::ScopedLock sl(lock); modulationFeedback = juce::jlimit(0.0f, 0.85f, value); }
    float getModulationRate() const { return modulationRate; }
    float getModulationFeedback() const { return modulationFeedback; }
    void setModulationDepth(float value) { const juce::ScopedLock sl(lock); modulationDepth = juce::jlimit(0.0f, 1.0f, value); }
    int getModulationMode() const { return modulationMode; }
    float getModulationDepth() const { return modulationDepth; }
    int getPlayStep() const { return playStep.load(); }
    void toggleAccent(int track, int step) {
        const juce::ScopedLock sl(lock);
        accents[(size_t)track][(size_t)step] = !accents[(size_t)track][(size_t)step];
        if (accents[(size_t)track][(size_t)step]) {
            pattern[(size_t)track][(size_t)step] = true;
            if (track == 3 || track == 4)
                pattern[(size_t)(track == 3 ? 4 : 3)][(size_t)step] = false;
        }
    }
    bool getAccent(int track, int step) const {
        const juce::ScopedLock sl(lock);
        return accents[(size_t)track][(size_t)step];
    }
    void generate(int style) {
        const juce::ScopedLock sl(lock);
        styleIndex = juce::jlimit(0, 3, style);
        for (auto& row : pattern) row.fill(false);
        for (auto& row : accents) row.fill(false);
        // Generate a new complete kit groove, not merely a different hat lane.
        // Every press generates a fresh, complete kit groove. Preserve a clear
        // kick anchor and style-specific snare while varying syncopation/density.
        const int kickShift = random.nextInt(4);
        const int kickExtra = random.nextInt(16);
        const int snareShift = random.nextBool() ? 0 : 1;
        const int hatPhase = random.nextInt(2);
        const float density = 0.18f + random.nextFloat() * 0.42f;
        for (int step = 0; step < steps; ++step) {
            const bool beat = step % 4 == 0;
            const bool offbeat = step % 4 == 2;
            if (styleIndex == 0) { // Trap: half-time with skittering kick
                pattern[0][(size_t)step] = step == 0 || step == kickExtra
                    || (step == 10 && random.nextBool())
                    || (step == 7 && random.nextFloat() < density);
                pattern[1][(size_t)step] = step == 8 || (step == 15 && random.nextFloat() < density * 0.5f);
                pattern[2][(size_t)step] = step == 12 && random.nextFloat() < density;
            } else if (styleIndex == 1) { // House: four-on-floor with optional anticipations
                pattern[0][(size_t)step] = beat || (step == kickExtra && random.nextFloat() < density);
                pattern[1][(size_t)step] = step == 4 || step == 12;
                pattern[2][(size_t)step] = (step == 7 || step == 15) && random.nextFloat() < density;
            } else if (styleIndex == 2) { // Techno: industrial kick, snare and tom syncopation
                pattern[0][(size_t)step] = beat || (step == kickExtra && random.nextFloat() < density);
                pattern[1][(size_t)step] = step == 12 || (step == 4 && random.nextBool());
                pattern[2][(size_t)step] = (step == 3 || step == 11) && random.nextFloat() < density;
                pattern[5][(size_t)step] = (step == 6 || step == 14 || step == kickShift + 8)
                                            && random.nextFloat() < density + 0.12f;
            } else { // Boom bap: deliberately broken kick with a solid backbeat
                pattern[0][(size_t)step] = step == 0 || step == kickExtra
                    || (step == 6 + kickShift && random.nextFloat() < 0.85f)
                    || (step == 14 && random.nextFloat() < density);
                pattern[1][(size_t)step] = step == 4 + snareShift || step == 12 + snareShift;
                pattern[2][(size_t)step] = (step == 3 || step == 11 || step == 15)
                                            && random.nextFloat() < density;
            }
            if (step == 0) pattern[0][0] = true; // never a beat without a downbeat kick
            if (step == 15 && random.nextFloat() < density * 0.45f)
                pattern[5][(size_t)step] = true;
            pattern[3][(size_t)step] = (step % 2 == hatPhase);
            if (copeland > 0.0f && step % 2 != hatPhase
                && random.nextFloat() < copeland * 0.8f)
                pattern[3][(size_t)step] = true;
            pattern[4][(size_t)step] = offbeat && random.nextFloat() <
                (styleIndex == 1 ? 0.72f : density * 0.4f);
            if (copeland > 0.85f) {
                const int phrase = step % 8;
                pattern[3][(size_t)step] = phrase == 0 || phrase == 1
                                         || phrase == 3 || phrase == 4 || phrase == 7;
            }
            if (pattern[4][(size_t)step]) pattern[3][(size_t)step] = false;
            if (random.nextFloat() < density * 0.25f && pattern[0][(size_t)step])
                accents[0][(size_t)step] = true;
        }
    }
    void regenerateHats() {
        const juce::ScopedLock sl(lock);
        for (int step = 0; step < steps; ++step) {
            bool closed = step % 2 == 0;
            if (copeland > 0.85f) {
                const int phrase = step % 8;
                closed = phrase == 0 || phrase == 1 || phrase == 3 || phrase == 4 || phrase == 7;
            } else if (step % 2 != 0 && random.nextFloat() < copeland * 0.8f)
                closed = true;
            pattern[3][(size_t)step] = closed && !pattern[4][(size_t)step];
        }
    }
    void toggle(int track, int step) {
        const juce::ScopedLock sl(lock);
        pattern[(size_t)track][(size_t)step] = !pattern[(size_t)track][(size_t)step];
        if (pattern[(size_t)track][(size_t)step] && (track == 3 || track == 4))
            pattern[(size_t)(track == 3 ? 4 : 3)][(size_t)step] = false;
        if (!pattern[(size_t)track][(size_t)step]) accents[(size_t)track][(size_t)step] = false;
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
                const bool accent = accents[(size_t)t][(size_t)s];
                const float signedRandom = random.nextFloat() * 2.0f - 1.0f;
                const float velocity = accent
                    ? (1.0f + accentLevel) * (1.0f + signedRandom * accentVariation)
                    : (1.0f + signedRandom * normalVariation);
                const auto midiVelocity = (juce::uint8)juce::jlimit(1, 127, juce::roundToInt(velocity * 100.0f));
                seq.addEvent(juce::MidiMessage::noteOn(10, notes[(size_t)t], midiVelocity), tick);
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
        root.setProperty("normalVariation", normalVariation, nullptr);
        root.setProperty("accentLevel", accentLevel, nullptr);
        root.setProperty("accentVariation", accentVariation, nullptr);
        root.setProperty("modulationMode", modulationMode, nullptr);
        root.setProperty("modulationDepth", modulationDepth, nullptr);
        root.setProperty("modulationRate", modulationRate, nullptr);
        root.setProperty("modulationFeedback", modulationFeedback, nullptr);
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
            juce::String accentBits;
            for (bool a : accents[(size_t)t]) accentBits += a ? "1" : "0";
            lane.setProperty("accents", accentBits, nullptr);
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
        normalVariation = juce::jlimit(0.0f, 1.0f, (float)tree.getProperty("normalVariation", 0.0));
        accentLevel = juce::jlimit(0.0f, 0.6f, (float)tree.getProperty("accentLevel", 0.0));
        accentVariation = juce::jlimit(0.0f, 1.0f, (float)tree.getProperty("accentVariation", 0.0));
        modulationMode = (int)tree.getProperty("modulationMode", 0);
        modulationDepth = (float)tree.getProperty("modulationDepth", 0.5);
        modulationRate = (float)tree.getProperty("modulationRate", 0.35);
        modulationFeedback = (float)tree.getProperty("modulationFeedback", 0.3);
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
            auto accentBits = lane.getProperty("accents").toString();
            for (int s = 0; s < steps; ++s)
                accents[(size_t)t][(size_t)s] = s < accentBits.length() && accentBits[s] == '1';
            // Sample paths are restored below by the message thread, never read audio files in processBlock.
            samplePaths[(size_t)t] = lane.getProperty("sample").toString();
        }
    }
    bool savePreset(const juce::File& file) {
        juce::MemoryBlock data;
        getStateInformation(data);
        return file.replaceWithData(data.getData(), data.getSize());
    }
    bool loadPreset(const juce::File& file) {
        juce::MemoryBlock data;
        if (!file.loadFileAsData(data) || data.isEmpty()) return false;
        setStateInformation(data.getData(), (int)data.getSize());
        return true;
    }
    juce::AudioProcessorEditor* createEditor() override;
    int styleIndex = 0;
private:
    struct Voice { bool active = false; int track = 0; double phase = 0, increment = 1, age = 0, previousNoise = 0; float velocity = 1.0f; };
    void trigger(int t, float velocity = 1.0f) {
        Voice& v = voices[nextVoice++ % voices.size()];
        v = {};
        v.active = true; v.track = t; v.velocity = velocity;
        v.increment = sampleRates[(size_t)t] / sampleRate;
    }
    struct PendingNoteOff { int track; int remaining; };
    std::vector<PendingNoteOff> pendingNoteOffs;
    struct ScheduledHit { int track; int remaining; bool accent; };
    std::vector<ScheduledHit> bursts;
    std::atomic<int> playStep {-1};
    mutable juce::CriticalSection lock;
    std::array<std::array<bool, steps>, tracks> pattern {};
    std::array<std::array<bool, steps>, tracks> accents {};
    std::array<float, tracks> levels {0.9f,0.8f,0.65f,0.6f,0.5f,0.7f};
    std::array<float, tracks> decay {0.55f,0.35f,0.25f,0.15f,0.65f,0.4f};
    std::array<float, tracks> pans {};
    std::array<juce::AudioBuffer<float>, tracks> samples;
    std::array<double, tracks> sampleRates {44100,44100,44100,44100,44100,44100};
    std::array<juce::String, tracks> samplePaths;
    std::array<Voice, 32> voices {};
    size_t nextVoice = 0;
    float normalVariation = 0.0f, accentLevel = 0.0f, accentVariation = 0.0f;
    float copeland = 0.0f, variation = 0.0f, echoMix = 0.3f, feedback = 0.4f, age = 0.5f, wow = 0.2f;
    int delayDivision = 1, modulationMode = 0;
    float modulationDepth = 0.5f, modulationRate = 0.35f, modulationFeedback = 0.3f;
    std::vector<float> flangeBuffer;
    size_t flangeWrite = 0;
    float phaseState = 0.0f;
    std::vector<float> delayL, delayR;
    size_t delayWrite = 0;
    float delayFilterL = 0.0f, delayFilterR = 0.0f;
    double flutterPhase = 0.0;
    double sampleRate = 44100;
    int lastStep = -1;
    juce::Random random;
    juce::AudioFormatManager formats;
};

class BeatForgeEditor final : public juce::AudioProcessorEditor, public juce::FileDragAndDropTarget, private juce::Timer {
public:
    explicit BeatForgeEditor(BeatForgeProcessor& p) : juce::AudioProcessorEditor(p), beatProcessor(p) {
        setSize(800, 480);
        startTimerHz(20);
        addAndMakeVisible(title);
        title.setText("BEATFORGE  /  HYBRID RHYTHM LAB", juce::dontSendNotification);
        title.setFont(juce::Font(juce::FontOptions(25.0f, juce::Font::bold)));
        title.setColour(juce::Label::textColourId, juce::Colour(0xffdfb777));
        addAndMakeVisible(style);
        style.addItemList({"Trap", "House", "Techno", "Boom Bap"}, 1);
        style.setSelectedId(beatProcessor.styleIndex + 1, juce::dontSendNotification);
        style.onChange = [this] { beatProcessor.generate(style.getSelectedId() - 1); refresh(); };
        addAndMakeVisible(generate);
        generate.setButtonText("GENERATE");
        generate.onClick = [this] { beatProcessor.generate(style.getSelectedId() - 1); refresh(); };
        addAndMakeVisible(copelandLabel);
        copelandLabel.setText("HAT DNA  /  RUDD  -  COPELAND", juce::dontSendNotification);
        copelandLabel.setColour(juce::Label::textColourId, juce::Colour(0xffdfb777));
        addAndMakeVisible(copelandKnob);
        copelandKnob.setSliderStyle(juce::Slider::LinearHorizontal);
        copelandKnob.setTextBoxStyle(juce::Slider::NoTextBox, false, 0, 0);
        copelandKnob.setRange(0.0, 1.0, 0.01);
        copelandKnob.setValue(beatProcessor.getCopeland(), juce::dontSendNotification);
        copelandKnob.onValueChange = [this] {
            beatProcessor.setCopeland((float)copelandKnob.getValue());
            // Hat DNA must not rewrite the kick, snare, clap or tom patterns.
            beatProcessor.regenerateHats();
            refresh();
        };
        addAndMakeVisible(variationLabel);
        variationLabel.setText("HAT MOTION  /  LIVE VARIATION", juce::dontSendNotification);
        variationLabel.setColour(juce::Label::textColourId, juce::Colour(0xffdfb777));
        addAndMakeVisible(variationKnob);
        variationKnob.setSliderStyle(juce::Slider::LinearHorizontal);
        variationKnob.setTextBoxStyle(juce::Slider::NoTextBox, false, 0, 0);
        variationKnob.setRange(0.0, 1.0, 0.01);
        variationKnob.setValue(beatProcessor.getVariation(), juce::dontSendNotification);
        variationKnob.onValueChange = [this] { beatProcessor.setVariation((float)variationKnob.getValue()); };
        addAndMakeVisible(dynamicsLabel);
        dynamicsLabel.setText("DYNAMICS  /  HUMAN FEEL", juce::dontSendNotification);
        dynamicsLabel.setColour(juce::Label::textColourId, juce::Colour(0xffdfb777));
        setupSlider(normalDynamicsKnob, beatProcessor.getNormalVariation(), 0.0, 1.0,
                    [this](double v) { beatProcessor.setNormalVariation((float)v); });
        setupSlider(accentLevelKnob, beatProcessor.getAccentLevel(), 0.0, 0.6,
                    [this](double v) { beatProcessor.setAccentLevel((float)v); });
        setupSlider(accentDynamicsKnob, beatProcessor.getAccentVariation(), 0.0, 1.0,
                    [this](double v) { beatProcessor.setAccentVariation((float)v); });
        addAndMakeVisible(echoLabel);
        echoLabel.setText("MAGNETIC ECHO  /  HATS ONLY", juce::dontSendNotification);
        echoLabel.setColour(juce::Label::textColourId, juce::Colour(0xffdfb777));
        setupSlider(mixKnob, 0.3, 0.0, 1.0, [this](double v){ beatProcessor.setEchoMix((float)v); });
        setupSlider(feedbackKnob, 0.22, 0.0, 0.90, [this](double v){ beatProcessor.setEchoFeedback((float)v); });
        setupSlider(ageKnob, 0.5, 0.0, 1.0, [this](double v){ beatProcessor.setEchoAge((float)v); });
        setupSlider(wowKnob, 0.2, 0.0, 1.0, [this](double v){ beatProcessor.setEchoWow((float)v); });
        addAndMakeVisible(division);
        division.addItemList({"1/16", "1/8", "Dotted 1/8"}, 1);
        division.setSelectedId(2, juce::dontSendNotification);
        division.onChange = [this]{ beatProcessor.setEchoDivision(division.getSelectedId() - 1); };
        addAndMakeVisible(modulationLabel);
        modulationLabel.setText("HAT MOD FX", juce::dontSendNotification);
        modulationLabel.setColour(juce::Label::textColourId, juce::Colour(0xffdfb777));
        addAndMakeVisible(modulation);
        modulation.addItemList({"OFF", "FLANGER", "PHASER"}, 1);
        modulation.setSelectedId(beatProcessor.getModulationMode() + 1, juce::dontSendNotification);
        modulation.onChange = [this] { beatProcessor.setModulationMode(modulation.getSelectedId() - 1); };
        setupSlider(modDepth, beatProcessor.getModulationDepth(), 0.0, 1.0,
                    [this](double v) { beatProcessor.setModulationDepth((float)v); });
        setupSlider(modRate, beatProcessor.getModulationRate(), 0.0, 1.0,
                    [this](double v) { beatProcessor.setModulationRate((float)v); });
        setupSlider(modFeedback, beatProcessor.getModulationFeedback(), 0.0, 0.85,
                    [this](double v) { beatProcessor.setModulationFeedback((float)v); });
        addAndMakeVisible(saveButton);
        saveButton.setButtonText("SAVE");
        saveButton.onClick = [this] {
            chooser = std::make_unique<juce::FileChooser>("Save BeatForge preset",
                juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile("My Beat.bforge"), "*.bforge");
            chooser->launchAsync(juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles | juce::FileBrowserComponent::warnAboutOverwriting,
                [this](const juce::FileChooser& fc) {
                    auto file = fc.getResult();
                    if (file != juce::File()) beatProcessor.savePreset(file.withFileExtension(".bforge"));
                });
        };
        addAndMakeVisible(openButton);
        openButton.setButtonText("LOAD");
        openButton.onClick = [this] {
            chooser = std::make_unique<juce::FileChooser>("Load BeatForge preset", juce::File(), "*.bforge");
            chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                [this](const juce::FileChooser& fc) {
                    auto file = fc.getResult();
                    if (file != juce::File() && beatProcessor.loadPreset(file)) {
                        style.setSelectedId(beatProcessor.styleIndex + 1, juce::dontSendNotification);
                        copelandKnob.setValue(beatProcessor.getCopeland(), juce::dontSendNotification);
                        variationKnob.setValue(beatProcessor.getVariation(), juce::dontSendNotification);
                        modulation.setSelectedId(beatProcessor.getModulationMode() + 1, juce::dontSendNotification);
                        refresh();
                    }
                });
        };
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
            lane.load.setButtonText("DROP / LOAD");
            lane.load.onClick = [this, t] {
                chooser = std::make_unique<juce::FileChooser>("Load WAV or AIFF", juce::File(), "*.wav;*.aif;*.aiff");
                chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                    [this, t](const juce::FileChooser& fc) { auto f = fc.getResult(); if (f != juce::File()) beatProcessor.loadSample(t, f); });
            };
            for (int s = 0; s < steps; ++s) {
                auto& b = lane.buttons[(size_t)s];
                addAndMakeVisible(b);
                b.setClickingTogglesState(false);
                b.onClick = [this, t, s] {
                    if (juce::ModifierKeys::getCurrentModifiersRealtime().isCommandDown())
                        beatProcessor.toggleAccent(t, s);
                    else
                        beatProcessor.toggle(t, s);
                    refresh();
                };
            }
            setupSlider(lane.volume, beatProcessor.getLevel(t), 0.0, 1.5, [this,t](double v){ beatProcessor.setLevel(t,(float)v); });
            setupSlider(lane.decay, beatProcessor.getDecay(t), 0.0, 1.0, [this,t](double v){ beatProcessor.setDecay(t,(float)v); });
            setupSlider(lane.pan, beatProcessor.getPan(t), -1.0, 1.0, [this,t](double v){ beatProcessor.setPan(t,(float)v); });
        }
        refresh();
    }
    bool isInterestedInFileDrag(const juce::StringArray& files) override {
        for (auto& f : files)
            if (f.endsWithIgnoreCase(".wav") || f.endsWithIgnoreCase(".aif") || f.endsWithIgnoreCase(".aiff"))
                return true;
        return false;
    }
    void filesDropped(const juce::StringArray& files, int x, int y) override {
        juce::ignoreUnused(x);
        const int t = ((int)(y * 1.5f) - 270) / 62;
        if (y * 1.5f >= 270 && t >= 0 && t < tracks && !files.isEmpty())
            beatProcessor.loadSample(t, juce::File(files[0]));
    }
    void paint(juce::Graphics& g) override {
        const auto charcoal = juce::Colour(0xff252720);
        const auto brass = juce::Colour(0xffd7b478);
        const auto ivory = juce::Colour(0xffe6dcc5);
        g.fillAll(charcoal);
        g.addTransform(juce::AffineTransform::scale(2.0f / 3.0f));
        g.setColour(juce::Colour(0xff35382f));
        g.fillRoundedRectangle(15.0f, 14.0f, 1170.0f, 690.0f, 12.0f);
        g.setColour(brass);
        g.drawRoundedRectangle(15.0f, 14.0f, 1170.0f, 690.0f, 12.0f, 1.5f);
        g.setFont(12.0f);
        g.drawText("ANALOG RHYTHM SYSTEM  /  MODEL BF-76", 745, 27, 420, 22, juce::Justification::centredRight);
        g.setColour(juce::Colour(0xff161a18));
        g.fillRoundedRectangle(28.0f, 132.0f, 1144.0f, 120.0f, 7.0f);
        g.setColour(brass);
        g.drawText("TAPE MIX", 780, 153, 80, 20, juce::Justification::centred);
        g.drawText("REPEATS", 875, 153, 80, 20, juce::Justification::centred);
        g.drawText("AGE", 970, 153, 80, 20, juce::Justification::centred);
        g.drawText("WOW", 1065, 153, 80, 20, juce::Justification::centred);
        g.drawText("LEVEL", 960, 262, 65, 20, juce::Justification::centred);
        g.drawText("DECAY", 1030, 262, 65, 20, juce::Justification::centred);
        g.drawText("PAN", 1100, 262, 65, 20, juce::Justification::centred);
        g.setColour(ivory);
        g.drawText("DROP WAV / AIFF  |  CMD + STEP = ACCENT  |  LIVE MIDI: CH 10", 35, 682, 1120, 19, juce::Justification::left);
        g.drawText("NORMAL VAR", 635, 636, 115, 20, juce::Justification::centred);
        g.drawText("ACCENT LEVEL", 805, 636, 125, 20, juce::Justification::centred);
        g.drawText("ACCENT VAR", 975, 636, 125, 20, juce::Justification::centred);

    }
    void resized() override {
        auto scaled = [](juce::Component& c, int x, int y, int w, int h) {
            c.setBounds(juce::roundToInt(x * (2.0f / 3.0f)),
                        juce::roundToInt(y * (2.0f / 3.0f)),
                        juce::roundToInt(w * (2.0f / 3.0f)),
                        juce::roundToInt(h * (2.0f / 3.0f)));
        };
        scaled(title,38, 29, 690, 45);
        scaled(style,36, 82, 155, 32);
        scaled(generate,206, 82, 155, 32);
        scaled(exportButton,376, 82, 180, 32);
        scaled(copelandLabel,37, 145, 355, 23);
        scaled(copelandKnob,38, 180, 345, 32);
        scaled(variationLabel,408, 145, 330, 23);
        scaled(variationKnob,409, 180, 327, 32);
        scaled(echoLabel,785, 136, 365, 23);
        scaled(mixKnob,795, 178, 52, 52);
        scaled(feedbackKnob,890, 178, 52, 52);
        scaled(ageKnob,985, 178, 52, 52);
        scaled(wowKnob,1080, 178, 52, 52);
        scaled(division,592, 82, 160, 32);
        scaled(modulationLabel, 805, 68, 160, 23);
        scaled(modulation, 805, 94, 150, 34);
        scaled(modDepth, 975, 89, 72, 43);
        scaled(modRate, 1040, 89, 72, 43);
        scaled(modFeedback, 1100, 89, 72, 43);
        scaled(saveButton, 760, 35, 100, 30);
        scaled(openButton, 865, 35, 100, 30);
        scaled(dynamicsLabel, 35, 638, 300, 24);
        scaled(normalDynamicsKnob, 735, 632, 54, 45);
        scaled(accentLevelKnob, 905, 632, 54, 45);
        scaled(accentDynamicsKnob, 1075, 632, 54, 45);
        for (int t = 0; t < tracks; ++t) {
            const int y = 282 + t * 62;
            auto& lane = lanes[(size_t)t];
            scaled(lane.name,36, y, 108, 34);
            for (int step = 0; step < steps; ++step)
                scaled(lane.buttons[(size_t)step],150 + step * 43, y + 2, 37, 32);
            scaled(lane.volume,956, y - 7, 72, 49);
            scaled(lane.decay,1026, y - 7, 72, 49);
            scaled(lane.pan,1096, y - 7, 72, 49);
            scaled(lane.load,840, y, 113, 34);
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
        slider.setColour(juce::Slider::rotarySliderFillColourId, juce::Colour(0xffe0b56d));
        slider.setColour(juce::Slider::rotarySliderOutlineColourId, juce::Colour(0xff747c6c));
        slider.setColour(juce::Slider::thumbColourId, juce::Colour(0xfff4d28a));
        slider.setTextBoxStyle(juce::Slider::NoTextBox, false, 0, 0);
        slider.setRange(min, max, 0.01);
        slider.setValue(value, juce::dontSendNotification);
        slider.onValueChange = [&slider, fn] { fn(slider.getValue()); };
    }
    void timerCallback() override {
        const int current = beatProcessor.getPlayStep();
        if (current != lastDisplayedStep) {
            lastDisplayedStep = current;
            refresh();
        }
    }
    void refresh() {
        for (int t = 0; t < tracks; ++t) for (int s = 0; s < steps; ++s) {
            auto& b = lanes[(size_t)t].buttons[(size_t)s];
            bool on = beatProcessor.getStep(t, s);
            const bool accent = beatProcessor.getAccent(t, s);
            b.setButtonText(accent ? "!" : on ? "X" : "");


            // Bright gold playhead, burnt-red accents, copper normal hits.
            b.setColour(juce::TextButton::buttonColourId,
                        s == lastDisplayedStep ? juce::Colour(0xffe6d389)
                        : accent ? juce::Colour(0xffaa4934)
                        : on ? juce::Colour(0xffb87342) : juce::Colour(0xff4c5148));
            b.setColour(juce::TextButton::textColourOffId,
                        s == lastDisplayedStep ? juce::Colour(0xff252720)
                        : juce::Colour(0xfff0e2bd));
        }
    }
    BeatForgeProcessor& beatProcessor;
    int lastDisplayedStep = -1;
    juce::Label title, copelandLabel, variationLabel, echoLabel, modulationLabel, dynamicsLabel;
    juce::Slider mixKnob, feedbackKnob, ageKnob, wowKnob, modDepth, modRate, modFeedback;
    juce::Slider normalDynamicsKnob, accentLevelKnob, accentDynamicsKnob;
    juce::ComboBox division, modulation;
    juce::Slider copelandKnob, variationKnob;
    juce::ComboBox style;
    juce::TextButton generate, exportButton, saveButton, openButton;
    std::array<Lane, tracks> lanes;
    std::unique_ptr<juce::FileChooser> chooser;
};
juce::AudioProcessorEditor* BeatForgeProcessor::createEditor() { return new BeatForgeEditor(*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new BeatForgeProcessor(); }
