// QuickVoice v2 - CapCut-style live audio suite (VST3, JUCE)
// Chain: Low-cut -> Noise Reduction -> Auto Volume -> Voice Changer/Effects -> EQ
//        -> Compressor -> Makeup -> Chorus -> Echo -> Reverb -> Output -> Limiter
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_dsp/juce_dsp.h>
#include <cmath>
#include <array>
#include <vector>

namespace
{
    struct Preset    { float nr, gate, lowCut, bass, mid, treble, compThr, ratio, makeup, ceiling; };
    struct VoiceChar { float pitch; int fx; };
    struct Room      { float revMix, revSize, echoMix, echoTime, echoFb; };

    // choice index 1..4 (0 = Custom)
    const std::array<Preset, 4> kPresets {{
        //  nr   gate  lowcut bass mid treble compT ratio makeup ceil
        {  60, -45,   90,  -2,  1,   3,  -18,  3,    3,   -1 },  // Clear Voice
        {  50, -48,   70,   2,  0,   1,  -20,  3,    4,   -1 },  // Podcast Warm
        {  90, -38,  120,  -5,  2,   2,  -16,  4,    4,   -1 },  // Noisy Room
        {  70, -40,  100,  -2,  2,   2,  -15,  5,    2,   -2 }   // Gaming
    }};

    // Normal, Deep Man, High/Girl, Chipmunk, Monster, Robot, Alien, Telephone, Megaphone
    const std::array<VoiceChar, 9> kVoices {{
        { 0, 0 }, { -4, 0 }, { 4, 0 }, { 8, 0 }, { -8, 0 }, { 0, 1 }, { 3, 2 }, { 0, 3 }, { 0, 4 }
    }};

    // Off, Studio, Bathroom, Hall, Cave, Stadium, Echo   (reverb %, size %, echo %, echo ms, feedback %)
    const std::array<Room, 7> kRooms {{
        {  0, 50,  0, 300, 30 }, { 12, 30,  0, 300, 30 }, { 30, 35,  0, 300, 30 },
        { 35, 75,  0, 300, 30 }, { 50, 90, 20, 380, 40 }, { 40, 85, 30, 260, 35 },
        { 10, 40, 45, 320, 50 }
    }};

    using Filter     = juce::dsp::IIR::Filter<float>;
    using Coeffs     = juce::dsp::IIR::Coefficients<float>;
    using Duplicator = juce::dsp::ProcessorDuplicator<Filter, Coeffs>;

    // Simple real-time pitch shifter (two crossfading delay taps)
    struct PitchShifter
    {
        std::vector<float> buf;
        int size = 0, w = 0, pos = 0;
        float phase = 0.0f;

        void prepare (double sr)
        {
            w = (int) (0.06 * sr);
            size = w + 8;
            buf.assign ((size_t) size, 0.0f);
            pos = 0; phase = 0.0f;
        }

        float process (float x, float ratio)
        {
            buf[(size_t) pos] = x;
            float out = 0.0f;
            for (int k = 0; k < 2; ++k)
            {
                float ph = phase + 0.5f * (float) k;
                if (ph >= 1.0f) ph -= 1.0f;
                const float d = ph * (float) w + 1.0f;
                float rp = (float) pos - d;
                if (rp < 0.0f) rp += (float) size;
                const int i0 = (int) rp;
                const float fr = rp - (float) i0;
                int i1 = i0 + 1; if (i1 >= size) i1 = 0;
                const float s = buf[(size_t) i0] * (1.0f - fr) + buf[(size_t) i1] * fr;
                out += s * 0.5f * (1.0f - std::cos (juce::MathConstants<float>::twoPi * ph));
            }
            if (++pos >= size) pos = 0;
            phase += (1.0f - ratio) / (float) w;
            phase -= std::floor (phase);
            return out;
        }
    };
}

class QuickVoiceProcessor : public juce::AudioProcessor,
                            private juce::AudioProcessorValueTreeState::Listener,
                            private juce::AsyncUpdater
{
public:
    QuickVoiceProcessor()
        : AudioProcessor (BusesProperties()
                              .withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
                              .withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
          apvts (*this, nullptr, "STATE", createLayout())
    {
        for (auto id : { "preset", "voice", "room" })
            apvts.addParameterListener (id, this);

        auto g = [this] (const char* id) { return apvts.getRawParameterValue (id); };
        pNr = g ("nr"); pGate = g ("gate"); pLowCut = g ("lowcut"); pBass = g ("bass");
        pMid = g ("mid"); pTreble = g ("treble"); pCompThr = g ("compthr"); pRatio = g ("ratio");
        pMakeup = g ("makeup"); pCeiling = g ("ceiling"); pAutoVol = g ("autovol");
        pAutoTarget = g ("autotarget"); pPitch = g ("pitch"); pFx = g ("fx");
        pChorus = g ("chorus"); pEchoMix = g ("echomix"); pEchoTime = g ("echotime");
        pEchoFb = g ("echofb"); pRevMix = g ("revmix"); pRevSize = g ("revsize"); pOut = g ("output");
        syncLast();
    }

    ~QuickVoiceProcessor() override
    {
        cancelPendingUpdate();
        for (auto id : { "preset", "voice", "room" })
            apvts.removeParameterListener (id, this);
    }

    //==============================================================================
    void prepareToPlay (double sr, int blockSize) override
    {
        sampleRate = sr;
        juce::dsp::ProcessSpec spec { sr, (juce::uint32) blockSize,
                                      (juce::uint32) juce::jmax (1, getTotalNumOutputChannels()) };
        lowCut.prepare (spec); bass.prepare (spec); mid.prepare (spec); treble.prepare (spec);
        teleHP.prepare (spec); teleLP.prepare (spec);
        comp.prepare (spec); makeup.prepare (spec); outGain.prepare (spec); limiter.prepare (spec);
        chorus.prepare (spec); reverb.prepare (spec);

        comp.setAttack (5.0f);  comp.setRelease (80.0f);
        limiter.setRelease (60.0f);
        chorus.setRate (1.2f); chorus.setDepth (0.25f); chorus.setCentreDelay (7.0f); chorus.setFeedback (0.0f);

        for (auto& ps : pitch) ps.prepare (sr);
        echoSize = (int) (1.05 * sr) + 8;
        for (auto& e : echoBuf) e.assign ((size_t) echoSize, 0.0f);
        echoW = 0; echoActive = false;

        envCoeff   = (float) std::exp (-1.0 / (0.060 * sr));
        openCoeff  = (float) std::exp (-1.0 / (0.003 * sr));
        closeCoeff = (float) std::exp (-1.0 / (0.150 * sr));
        env = 0.0f; gateGain = 1.0f; agcDb = 0.0f; lastAgcLin = 1.0f; ringPhase = 0.0;

        lowCut.reset(); bass.reset(); mid.reset(); treble.reset(); teleHP.reset(); teleLP.reset();
        comp.reset(); limiter.reset(); chorus.reset(); reverb.reset();
        lastEq = { -999.f, -999.f, -999.f, -999.f };
        lastFx = -1;
    }

    void releaseResources() override {}

    bool isBusesLayoutSupported (const BusesLayout& l) const override
    {
        auto o = l.getMainOutputChannelSet();
        return (o == juce::AudioChannelSet::mono() || o == juce::AudioChannelSet::stereo())
               && o == l.getMainInputChannelSet();
    }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;
        const int n = buffer.getNumSamples();
        for (int c = getTotalNumInputChannels(); c < getTotalNumOutputChannels(); ++c)
            buffer.clear (c, 0, n);
        const int numCh = juce::jmin (buffer.getNumChannels(), 2);

        updateFilters();

        juce::dsp::AudioBlock<float> block (buffer);
        juce::dsp::ProcessContextReplacing<float> ctx (block);

        // 1) low-cut
        lowCut.process (ctx);

        // 2) noise reduction (smooth downward expander) + level measurement
        const float nr        = pNr->load();
        const float floorGain = juce::Decibels::decibelsToGain (-nr * 0.4f);   // up to -40 dB
        const float thresh    = juce::Decibels::decibelsToGain (pGate->load());
        float sumSq = 0.0f; int cnt = 0;

        for (int s = 0; s < n; ++s)
        {
            float peak = 0.0f;
            for (int c = 0; c < numCh; ++c)
                peak = juce::jmax (peak, std::abs (buffer.getSample (c, s)));

            env = (peak > env) ? peak : peak + envCoeff * (env - peak);
            const float target = (nr <= 0.0f || env > thresh) ? 1.0f : floorGain;
            const float coeff  = (target > gateGain) ? openCoeff : closeCoeff;
            gateGain = target + coeff * (gateGain - target);

            for (int c = 0; c < numCh; ++c)
            {
                auto* d = buffer.getWritePointer (c);
                d[s] *= gateGain;
                if (env > thresh) { sumSq += d[s] * d[s]; ++cnt; }
            }
        }

        // 3) Auto Volume (normalize loudness while you speak)
        float desiredDb = 0.0f;
        if (pAutoVol->load() > 0.5f)
        {
            if (cnt > (n * numCh) / 4)
            {
                const float db = 10.0f * std::log10 (sumSq / (float) cnt + 1.0e-12f);
                desiredDb = juce::jlimit (-6.0f, 12.0f, pAutoTarget->load() - db);
            }
            else desiredDb = agcDb; // hold during silence
        }
        agcDb += (desiredDb - agcDb) * (1.0f - (float) std::exp (-(double) n / (sampleRate * 0.5)));
        const float newLin = juce::Decibels::decibelsToGain (agcDb);
        buffer.applyGainRamp (0, n, lastAgcLin, newLin);
        lastAgcLin = newLin;

        // 4) Voice changer: pitch + character effects
        const float st = pPitch->load();
        if (std::abs (st) > 0.01f)
        {
            const float ratio = std::pow (2.0f, st / 12.0f);
            for (int c = 0; c < numCh; ++c)
            {
                auto* d = buffer.getWritePointer (c);
                for (int s = 0; s < n; ++s) d[s] = pitch[(size_t) c].process (d[s], ratio);
            }
        }

        const int fx = (int) pFx->load();
        if (fx == 1 || fx == 2) // Robot / Alien (ring modulator)
        {
            const double f   = (fx == 1) ? 50.0 : 220.0;
            const float  mix = (fx == 1) ? 1.0f : 0.6f;
            const double inc = juce::MathConstants<double>::twoPi * f / sampleRate;
            for (int s = 0; s < n; ++s)
            {
                const float m = (float) std::sin (ringPhase);
                ringPhase += inc;
                if (ringPhase > juce::MathConstants<double>::twoPi) ringPhase -= juce::MathConstants<double>::twoPi;
                for (int c = 0; c < numCh; ++c)
                {
                    auto* d = buffer.getWritePointer (c);
                    d[s] = d[s] * (1.0f - mix) + d[s] * m * mix;
                }
            }
        }
        else if (fx == 3 || fx == 4) // Telephone / Megaphone
        {
            teleHP.process (ctx);
            teleLP.process (ctx);
            if (fx == 4)
                for (int c = 0; c < numCh; ++c)
                {
                    auto* d = buffer.getWritePointer (c);
                    for (int s = 0; s < n; ++s) d[s] = std::tanh (d[s] * 3.0f) * 0.6f;
                }
        }

        // 5) EQ
        bass.process (ctx); mid.process (ctx); treble.process (ctx);

        // 6) compressor + makeup
        comp.setThreshold (pCompThr->load());
        comp.setRatio (pRatio->load());
        comp.process (ctx);
        makeup.setGainDecibels (pMakeup->load());
        makeup.process (ctx);

        // 7) chorus
        const float chMix = pChorus->load() / 100.0f;
        if (chMix > 0.001f) { chorus.setMix (chMix); chorus.process (ctx); }

        // 8) echo
        const float eMix = pEchoMix->load() / 100.0f;
        const float fb   = juce::jmin (0.85f, pEchoFb->load() / 100.0f);
        if (eMix > 0.001f)
        {
            echoActive = true;
            const int d = juce::jlimit (1, echoSize - 2, (int) (pEchoTime->load() * 0.001 * sampleRate));
            for (int s = 0; s < n; ++s)
            {
                int r = echoW - d; if (r < 0) r += echoSize;
                for (int c = 0; c < numCh; ++c)
                {
                    auto* e = echoBuf[(size_t) c].data();
                    auto* x = buffer.getWritePointer (c);
                    const float y = e[r];
                    e[echoW] = x[s] + y * fb;
                    x[s] += y * eMix;
                }
                if (++echoW >= echoSize) echoW = 0;
            }
        }
        else if (echoActive)
        {
            for (auto& e : echoBuf) std::fill (e.begin(), e.end(), 0.0f);
            echoActive = false;
        }

        // 9) reverb
        const float rMix = pRevMix->load() / 100.0f;
        if (rMix > 0.001f)
        {
            juce::dsp::Reverb::Parameters rp;
            rp.roomSize = pRevSize->load() / 100.0f;
            rp.damping = 0.5f; rp.width = 1.0f; rp.freezeMode = 0.0f;
            rp.wetLevel = 0.6f * rMix;
            rp.dryLevel = 1.0f - 0.5f * rMix;
            reverb.setParameters (rp);
            reverb.process (ctx);
        }

        // 10) output volume + limiter
        outGain.setGainDecibels (pOut->load());
        outGain.process (ctx);
        limiter.setThreshold (pCeiling->load());
        limiter.process (ctx);
    }

    //==============================================================================
    juce::AudioProcessorEditor* createEditor() override { return new juce::GenericAudioProcessorEditor (*this); }
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "QuickVoice"; }
    bool acceptsMidi() const override  { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 2.0; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& dest) override
    {
        if (auto xml = apvts.copyState().createXml())
            copyXmlToBinary (*xml, dest);
    }

    void setStateInformation (const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary (data, size))
            if (xml->hasTagName (apvts.state.getType()))
            {
                apvts.replaceState (juce::ValueTree::fromXml (*xml));
                cancelPendingUpdate();   // keep saved custom values, don't re-apply presets
                syncLast();
            }
    }

private:
    //==============================================================================
    static juce::AudioProcessorValueTreeState::ParameterLayout createLayout()
    {
        using namespace juce;
        std::vector<std::unique_ptr<RangedAudioParameter>> p;

        p.push_back (std::make_unique<AudioParameterChoice> (ParameterID { "preset", 1 }, "1-Click Voice Cleanup",
                     StringArray { "Custom", "Clear Voice", "Podcast Warm", "Noisy Room", "Gaming" }, 1));
        p.push_back (std::make_unique<AudioParameterChoice> (ParameterID { "voice", 1 }, "2-Voice Character",
                     StringArray { "Normal", "Deep Man", "High / Girl", "Chipmunk", "Monster", "Robot", "Alien", "Telephone", "Megaphone" }, 0));
        p.push_back (std::make_unique<AudioParameterChoice> (ParameterID { "room", 1 }, "3-Room / Echo Effect",
                     StringArray { "Off", "Studio", "Bathroom", "Hall", "Cave", "Stadium", "Echo" }, 0));
        p.push_back (std::make_unique<AudioParameterBool> (ParameterID { "autovol", 1 }, "Auto Volume (Normalize)", true));

        auto f = [&] (const char* id, const char* name, float lo, float hi, float step, float def)
        {
            p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { id, 1 }, name,
                         NormalisableRange<float> (lo, hi, step), def));
        };

        const auto& d = kPresets[0]; // defaults = Clear Voice
        f ("nr",         "Noise Reduction %",      0.f, 100.f, 1.f,  d.nr);
        f ("gate",       "Noise Threshold dB",   -80.f, -10.f, 0.5f, d.gate);
        f ("lowcut",     "Low Cut Hz",            20.f, 300.f, 1.f,  d.lowCut);
        f ("autotarget", "Auto Volume Target dB",-30.f, -10.f, 0.5f, -18.f);
        f ("bass",       "Bass dB",              -12.f,  12.f, 0.5f, d.bass);
        f ("mid",        "Mid (Clarity) dB",     -12.f,  12.f, 0.5f, d.mid);
        f ("treble",     "Treble (Air) dB",      -12.f,  12.f, 0.5f, d.treble);
        f ("compthr",    "Compressor Thresh dB", -40.f,   0.f, 0.5f, d.compThr);
        f ("ratio",      "Compressor Ratio",       1.f,  10.f, 0.1f, d.ratio);
        f ("makeup",     "Makeup Gain dB",         0.f,  12.f, 0.5f, d.makeup);
        p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { "pitch", 1 }, "Pitch (semitones)",
                     NormalisableRange<float> (-12.f, 12.f, 0.1f), 0.f));
        p.push_back (std::make_unique<AudioParameterChoice> (ParameterID { "fx", 1 }, "Voice Effect",
                     StringArray { "None", "Robot", "Alien", "Telephone", "Megaphone" }, 0));
        f ("chorus",     "Chorus / Thicken %",     0.f, 100.f, 1.f,  0.f);
        f ("echomix",    "Echo Mix %",             0.f, 100.f, 1.f,  0.f);
        f ("echotime",   "Echo Time ms",          50.f, 800.f, 5.f,  300.f);
        f ("echofb",     "Echo Repeats %",         0.f,  85.f, 1.f,  30.f);
        f ("revmix",     "Reverb Mix %",           0.f, 100.f, 1.f,  0.f);
        f ("revsize",    "Reverb Room Size %",     0.f, 100.f, 1.f,  50.f);
        f ("ceiling",    "Limiter Ceiling dB",    -6.f,   0.f, 0.1f, d.ceiling);
        f ("output",     "Output Volume dB",     -12.f,  12.f, 0.5f, 0.f);

        return { p.begin(), p.end() };
    }

    void parameterChanged (const juce::String&, float) override { triggerAsyncUpdate(); }

    void syncLast()
    {
        lastPreset = (int) apvts.getRawParameterValue ("preset")->load();
        lastVoice  = (int) apvts.getRawParameterValue ("voice")->load();
        lastRoom   = (int) apvts.getRawParameterValue ("room")->load();
    }

    void handleAsyncUpdate() override
    {
        const int p = (int) apvts.getRawParameterValue ("preset")->load();
        const int v = (int) apvts.getRawParameterValue ("voice")->load();
        const int r = (int) apvts.getRawParameterValue ("room")->load();

        if (p != lastPreset)
        {
            lastPreset = p;
            if (p > 0 && p <= (int) kPresets.size())
            {
                const auto& x = kPresets[(size_t) (p - 1)];
                setParam ("nr", x.nr);           setParam ("gate", x.gate);
                setParam ("lowcut", x.lowCut);   setParam ("bass", x.bass);
                setParam ("mid", x.mid);         setParam ("treble", x.treble);
                setParam ("compthr", x.compThr); setParam ("ratio", x.ratio);
                setParam ("makeup", x.makeup);   setParam ("ceiling", x.ceiling);
            }
        }
        if (v != lastVoice)
        {
            lastVoice = v;
            if (v >= 0 && v < (int) kVoices.size())
            {
                setParam ("pitch", kVoices[(size_t) v].pitch);
                setParam ("fx", (float) kVoices[(size_t) v].fx);
            }
        }
        if (r != lastRoom)
        {
            lastRoom = r;
            if (r >= 0 && r < (int) kRooms.size())
            {
                const auto& x = kRooms[(size_t) r];
                setParam ("revmix", x.revMix);   setParam ("revsize", x.revSize);
                setParam ("echomix", x.echoMix); setParam ("echotime", x.echoTime);
                setParam ("echofb", x.echoFb);
            }
        }
    }

    void setParam (const char* id, float value)
    {
        if (auto* p = apvts.getParameter (id))
            p->setValueNotifyingHost (p->convertTo0to1 (value));
    }

    // only rebuild filter coefficients when something actually changed
    void updateFilters()
    {
        const std::array<float, 4> now { pLowCut->load(), pBass->load(), pMid->load(), pTreble->load() };
        if (now != lastEq)
        {
            lastEq = now;
            *lowCut.state = *Coeffs::makeHighPass (sampleRate, now[0]);
            *bass.state   = *Coeffs::makeLowShelf  (sampleRate, 150.0f,  0.707f, juce::Decibels::decibelsToGain (now[1]));
            *mid.state    = *Coeffs::makePeakFilter(sampleRate, 2000.0f, 0.8f,   juce::Decibels::decibelsToGain (now[2]));
            *treble.state = *Coeffs::makeHighShelf (sampleRate, 6000.0f, 0.707f, juce::Decibels::decibelsToGain (now[3]));
        }

        const int fx = (int) pFx->load();
        if (fx != lastFx)
        {
            lastFx = fx;
            if (fx == 3)
            {
                *teleHP.state = *Coeffs::makeHighPass (sampleRate, 400.0f);
                *teleLP.state = *Coeffs::makeLowPass  (sampleRate, 3400.0f);
            }
            else if (fx == 4)
            {
                *teleHP.state = *Coeffs::makeHighPass (sampleRate, 500.0f);
                *teleLP.state = *Coeffs::makeLowPass  (sampleRate, 3000.0f);
            }
        }
    }

    //==============================================================================
    juce::AudioProcessorValueTreeState apvts;
    std::atomic<float> *pNr {}, *pGate {}, *pLowCut {}, *pBass {}, *pMid {}, *pTreble {},
                       *pCompThr {}, *pRatio {}, *pMakeup {}, *pCeiling {}, *pAutoVol {}, *pAutoTarget {},
                       *pPitch {}, *pFx {}, *pChorus {}, *pEchoMix {}, *pEchoTime {}, *pEchoFb {},
                       *pRevMix {}, *pRevSize {}, *pOut {};

    Duplicator lowCut, bass, mid, treble, teleHP, teleLP;
    juce::dsp::Compressor<float> comp;
    juce::dsp::Gain<float>       makeup, outGain;
    juce::dsp::Limiter<float>    limiter;
    juce::dsp::Chorus<float>     chorus;
    juce::dsp::Reverb            reverb;
    std::array<PitchShifter, 2>  pitch;
    std::array<std::vector<float>, 2> echoBuf;

    double sampleRate = 44100.0, ringPhase = 0.0;
    int echoSize = 0, echoW = 0, lastFx = -1, lastPreset = 1, lastVoice = 0, lastRoom = 0;
    bool echoActive = false;
    float env = 0.0f, gateGain = 1.0f, envCoeff = 0.99f, openCoeff = 0.9f, closeCoeff = 0.999f;
    float agcDb = 0.0f, lastAgcLin = 1.0f;
    std::array<float, 4> lastEq { -999.f, -999.f, -999.f, -999.f };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (QuickVoiceProcessor)
};

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new QuickVoiceProcessor(); }
