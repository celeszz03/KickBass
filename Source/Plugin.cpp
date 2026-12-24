#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>
using namespace juce;

// name, crossover Hz, duck %, release (% of one beat)
struct Style { const char* name; float xover, depth, release; };
static const Style styles[] = {
  {"House",120,65,50}, {"Tech House",110,65,45}, {"Melodic House",120,55,65},
  {"Melodic Techno",110,75,60}, {"Techno",100,80,65}, {"Trance",120,80,45},
  {"Psy Trance",130,90,22}, {"Vinahouse",130,85,40}, {"Vinatrance",130,85,35} };

static constexpr int scopeSize = 4096;

class KickBass : public AudioProcessor
{
public:
    AudioProcessorValueTreeState params;
    std::atomic<float> meter { 0.0f };
    std::atomic<bool> hasKick { false };
    std::atomic<float> scopeKick[scopeSize] {}, scopeBass[scopeSize] {};
    std::atomic<int> capState { 0 };   // 0 idle, 1 listening, 2 ready
    std::vector<float> capKick, capBass;
    int capPos = 0, scopePos = 0;
    double sampleRate() const { return rate; }

    KickBass() : AudioProcessor (BusesProperties()
          .withInput ("Bass", AudioChannelSet::stereo(), true)
          .withInput ("Kick Sidechain", AudioChannelSet::stereo(), true)
          .withOutput ("Output", AudioChannelSet::stereo(), true)),
        params (*this, nullptr, "STATE", layout()) {}

    static AudioProcessorValueTreeState::ParameterLayout layout()
    {
        AudioProcessorValueTreeState::ParameterLayout l;
        auto add = [&l] (const char* id, const char* name, float lo, float hi, float def) {
            l.add (std::make_unique<AudioParameterFloat> (ParameterID { id, 1 }, name,
                   NormalisableRange<float> (lo, hi, 0.1f), def)); };
        add ("xover", "Crossover (Hz)", 60, 250, 120);
        add ("depth", "Duck (%)", 0, 100, 65);
        add ("release", "Release (% beat)", 10, 100, 50);
        add ("thresh", "Threshold (dB)", -48, 0, -18);
        add ("sub", "Sub (dB)", -12, 12, 0);
        add ("mid", "Bass mid (dB)", -12, 12, 0);
        l.add (std::make_unique<AudioParameterBool> (ParameterID { "mono", 1 }, "Mono sub", true));
        add ("delay", "Sub delay (ms)", 0, 10, 0);
        l.add (std::make_unique<AudioParameterBool> (ParameterID { "invert", 1 }, "Dao pha sub", false));
        l.add (std::make_unique<AudioParameterBool> (ParameterID { "bypass", 1 }, "Nghe goc", false));
        return l;
    }

    bool isBusesLayoutSupported (const BusesLayout& b) const override
    {
        auto side = b.getChannelSet (true, 1);
        return b.getMainInputChannelSet() == AudioChannelSet::stereo()
            && b.getMainOutputChannelSet() == AudioChannelSet::stereo()
            && (side.isDisabled() || side == AudioChannelSet::mono() || side == AudioChannelSet::stereo());
    }

    void prepareToPlay (double sr, int block) override
    {
        rate = sr;
        dsp::ProcessSpec spec { sr, (uint32) block, 2 };
        split.prepare (spec);
        kickLP.prepare (spec);
        kickLP.setType (dsp::LinkwitzRileyFilterType::lowpass);
        kickLP.setCutoffFrequency (180.0f);
        env = 0; gain = 1; hold = 0;
        delayBuf.assign ((size_t) (sr * 0.02) + 4, 0.0f); delayBufR = delayBuf; writePos = 0;
        capState = 0; capPos = 0;
        capKick.assign ((size_t) (sr * 6), 0.0f); capBass = capKick;
    }
    void releaseResources() override {}

    void processBlock (AudioBuffer<float>& buffer, MidiBuffer&) override
    {
        ScopedNoDenormals noDenormals;
        auto main = getBusBuffer (buffer, true, 0);
        auto side = getBusBuffer (buffer, true, 1);
        auto val = [this] (const char* id) { return params.getRawParameterValue (id)->load(); };

        double bpm = 128.0;
        if (auto* ph = getPlayHead())
            if (auto pos = ph->getPosition())
                if (auto t = pos->getBpm()) bpm = jmax (40.0, *t);

        split.setCutoffFrequency (val ("xover"));
        const float depth = val ("depth") / 100.0f;
        const float thresh = Decibels::decibelsToGain (val ("thresh"));
        const float subG = Decibels::decibelsToGain (val ("sub"));
        const float midG = Decibels::decibelsToGain (val ("mid"));
        const bool mono = val ("mono") > 0.5f;
        const double relSec = 60.0 / bpm * val ("release") / 100.0;
        const float relCoef = (float) std::exp (-3.0 / (relSec * rate));
        const float smooth = (float) std::exp (-1.0 / (0.002 * rate));
        float maxDuck = 0, kickPeak = 0;
        const bool bypass = val ("bypass") > 0.5f;
        const float sign = val ("invert") > 0.5f ? -1.0f : 1.0f;
        const int size = (int) delayBuf.size();
        const int delay = jlimit (0, size - 1, (int) (val ("delay") * 0.001 * rate));

        for (int i = 0; i < main.getNumSamples(); ++i)
        {
            float k = 0, kickMono = 0;
            for (int c = 0; c < jmin (2, side.getNumChannels()); ++c)
            {
                const float x = kickLP.processSample (c, side.getSample (c, i));
                k = jmax (k, std::abs (x));
                if (c == 0) kickMono = x;
            }
            kickPeak = jmax (kickPeak, k);

            const float target = jmin (1.0f, k / thresh);
            if (target >= env)  { env = target; hold = (int) (0.015 * rate); }
            else if (hold > 0)  --hold;
            else                env = target + (env - target) * relCoef;

            const float wanted = 1.0f - depth * env;
            gain = wanted + (gain - wanted) * smooth;
            maxDuck = jmax (maxDuck, 1.0f - gain);

            float low[2], high[2];
            for (int c = 0; c < 2; ++c)
                split.processSample (c, main.getSample (c, i), low[c], high[c]);
            if (mono) low[0] = low[1] = 0.5f * (low[0] + low[1]);
            const float rawSub = 0.5f * (low[0] + low[1]);
            if (capState.load() == 1 && (capPos > 0 || k > 0.02f))
            {
                capKick[(size_t) capPos] = kickMono; capBass[(size_t) capPos] = rawSub;
                if (++capPos >= (int) capKick.size()) { capPos = 0; capState = 2; }
            }

            delayBuf[(size_t) writePos] = low[0]; delayBufR[(size_t) writePos] = low[1];
            const size_t r = (size_t) ((writePos - delay + size) % size);
            const float out[2] = { delayBuf[r] * sign * subG * gain, delayBufR[r] * sign * subG * gain };
            writePos = (writePos + 1) % size;

            scopeKick[scopePos] = kickMono;
            scopeBass[scopePos] = bypass ? rawSub : 0.5f * (out[0] + out[1]);
            scopePos = (scopePos + 1) % scopeSize;

            if (! bypass)
                for (int c = 0; c < 2; ++c)
                    main.setSample (c, i, out[c] + high[c] * midG);
        }
        meter = maxDuck;
        hasKick = kickPeak > 0.001f;
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "KickBass Balancer"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const String getProgramName (int) override { return {}; }
    void changeProgramName (int, const String&) override {}

    void getStateInformation (MemoryBlock& data) override
    {
        if (auto xml = params.copyState().createXml()) copyXmlToBinary (*xml, data);
    }
    void setStateInformation (const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary (data, size)) params.replaceState (ValueTree::fromXml (*xml));
    }

private:
    dsp::LinkwitzRileyFilter<float> split, kickLP;
    double rate = 44100;
    float env = 0, gain = 1;
    int hold = 0, writePos = 0;
    std::vector<float> delayBuf, delayBufR;
};

// Fundamental frequency (30-200 Hz) by normalised autocorrelation; 0 if unclear
static float findPitch (const std::vector<float>& x, int start, int len, double sr)
{
    const int lo = (int) (sr / 200), hi = (int) (sr / 30);
    if (start < 0 || start + len + hi >= (int) x.size()) return 0;
    std::vector<float> score ((size_t) hi + 1, 0.0f);
    float best = 0;
    for (int lag = lo; lag <= hi; ++lag)
    {
        double ab = 0, aa = 1.0e-9, bb = 1.0e-9;
        for (int i = start; i < start + len; ++i)
        {
            const double a = x[(size_t) i], b = x[(size_t) (i + lag)];
            ab += a * b; aa += a * a; bb += b * b;
        }
        score[(size_t) lag] = (float) (ab / std::sqrt (aa * bb));
        best = jmax (best, score[(size_t) lag]);
    }
    if (best < 0.5f) return 0;
    for (int lag = lo + 1; lag < hi; ++lag)
        if (score[(size_t) lag] > 0.9f * best && score[(size_t) lag] >= score[(size_t) lag - 1]
            && score[(size_t) lag] >= score[(size_t) lag + 1])
            return (float) (sr / lag);
    return 0;
}

class Editor : public AudioProcessorEditor, private Timer
{
public:
    explicit Editor (KickBass& p) : AudioProcessorEditor (p), proc (p)
    {
        for (int i = 0; i < numElementsInArray (styles); ++i) box.addItem (styles[i].name, i + 1);
        box.setTextWhenNothingSelected ("Chon style...");
        box.setSelectedId (proc.params.state.getProperty ("style", 0), dontSendNotification);
        box.onChange = [this] {
            const int id = box.getSelectedId();
            if (id < 1) return;
            const auto& s = styles[id - 1];
            set ("xover", s.xover); set ("depth", s.depth); set ("release", s.release);
            proc.params.state.setProperty ("style", id, nullptr);
        };
        addAndMakeVisible (box);

        const char* ids[] = { "xover", "depth", "release", "thresh", "sub", "mid" };
        for (int i = 0; i < 6; ++i)
        {
            knob[i].setSliderStyle (Slider::RotaryHorizontalVerticalDrag);
            knob[i].setTextBoxStyle (Slider::TextBoxBelow, false, 70, 18);
            addAndMakeVisible (knob[i]);
            label[i].setText (proc.params.getParameter (ids[i])->getName (32), dontSendNotification);
            label[i].setJustificationType (Justification::centred);
            addAndMakeVisible (label[i]);
            att[i] = std::make_unique<AudioProcessorValueTreeState::SliderAttachment> (proc.params, ids[i], knob[i]);
        }
        addAndMakeVisible (mono);
        for (auto* b : { &invert, &bypass }) addAndMakeVisible (*b);
        invAtt = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (proc.params, "invert", invert);
        bypAtt = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (proc.params, "bypass", bypass);
        delay.setSliderStyle (Slider::LinearHorizontal);
        delay.setTextBoxStyle (Slider::TextBoxRight, false, 50, 20);
        addAndMakeVisible (delay);
        delAtt = std::make_unique<AudioProcessorValueTreeState::SliderAttachment> (proc.params, "delay", delay);
        addAndMakeVisible (autoMix);
        autoMix.onClick = [this] {
            proc.capState = 1;
            info = "Dang nghe... phat nhac co ca kick va bass (6 giay)";
        };
        monoAtt = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (proc.params, "mono", mono);
        setSize (660, 500);
        startTimerHz (30);
    }

    void paint (Graphics& g) override
    {
        g.fillAll (Colour (0xff17191f));
        g.setColour (Colours::white);
        g.drawText (proc.hasKick ? "Kick: OK" : "Kick: chua co tin hieu sidechain", 230, 12, 300, 26, Justification::left);
        g.setColour (Colour (0xff2c303a));
        g.fillRect (20, 215, 620, 16);
        g.setColour (Colour (0xffff8a3d));
        g.fillRect (20, 215, (int) (620 * shown), 16);

        g.setColour (Colour (0xff0e1014));
        g.fillRect (20, 290, 620, 160);
        drawSpectrum (g, proc.scopeKick, Colour (0xffff8a3d));
        drawSpectrum (g, proc.scopeBass, Colour (0xff4cb5e8));
        g.setColour (Colours::grey);
        for (int f : { 50, 100, 200 })
            g.drawText (String (f) + " Hz", xFor ((float) f) - 30, 432, 60, 16, Justification::centred);
        g.drawText ("Cam: kick   Xanh: sub", 28, 294, 250, 16, Justification::left);
        g.setColour (Colours::white);
        g.drawFittedText (info, 20, 455, 620, 40, Justification::centredLeft, 2);
    }

    void resized() override
    {
        box.setBounds (20, 12, 190, 26);
        mono.setBounds (540, 12, 110, 26);
        autoMix.setBounds (20, 245, 110, 30);
        bypass.setBounds (140, 245, 120, 30);
        invert.setBounds (265, 245, 130, 30);
        delay.setBounds (400, 245, 240, 30);
        for (int i = 0; i < 6; ++i)
        {
            label[i].setBounds (10 + i * 107, 55, 105, 20);
            knob[i].setBounds (10 + i * 107, 80, 105, 110);
        }
    }

private:
    void set (const char* id, float v)
    {
        auto* p = proc.params.getParameter (id);
        p->beginChangeGesture();
        p->setValueNotifyingHost (p->convertTo0to1 (v));
        p->endChangeGesture();
    }
    void timerCallback() override
    {
        shown = jmax (proc.meter.load(), shown * 0.8f);
        if (proc.capState.load() == 2) { analyse(); proc.capState = 0; }
        repaint();
    }

    static int xFor (float hz) { return 20 + (int) (620 * std::log (hz / 25.0f) / std::log (500.0f / 25.0f)); }

    void drawSpectrum (Graphics& g, const std::atomic<float>* src, Colour colour)
    {
        std::vector<float> d (scopeSize * 2, 0.0f);
        for (int i = 0; i < scopeSize; ++i) d[(size_t) i] = src[i].load();
        window.multiplyWithWindowingTable (d.data(), scopeSize);
        fft.performFrequencyOnlyForwardTransform (d.data());
        Path p;
        for (int i = 1; i < scopeSize / 2; ++i)
        {
            const float hz = (float) (i * proc.sampleRate() / scopeSize);
            if (hz < 25 || hz > 500) continue;
            const float db = Decibels::gainToDecibels (d[(size_t) i] / (scopeSize / 4), -60.0f);
            const float x = (float) xFor (hz), y = jmap (jmin (db, 0.0f), -60.0f, 0.0f, 450.0f, 290.0f);
            if (p.isEmpty()) p.startNewSubPath (x, y); else p.lineTo (x, y);
        }
        g.setColour (colour);
        g.strokePath (p, PathStrokeType (2.0f));
    }

    void analyse()
    {
        const auto& k = proc.capKick;
        const auto& b = proc.capBass;
        const double sr = proc.sampleRate();
        const int n = (int) k.size();
        float kp = 0, bp = 0;
        for (int i = 0; i < n; ++i) { kp = jmax (kp, std::abs (k[(size_t) i])); bp = jmax (bp, std::abs (b[(size_t) i])); }
        if (kp < 0.01f || bp < 0.01f) { info = "Khong du tin hieu kick hoac bass, thu lai"; return; }

        // polarity and delay that lose the least low end while the kick is playing
        double bestE = -1; int bestD = 0; bool bestInv = false;
        for (int inv = 0; inv < 2; ++inv)
            for (int step = 0; step <= 40; ++step)
            {
                const int d = (int) (step * 0.00025 * sr);
                double e = 0;
                for (int i = d; i < n; ++i)
                    if (std::abs (k[(size_t) i]) > 0.1f * kp)
                    {
                        const double v = k[(size_t) i] + (inv ? -1.0f : 1.0f) * b[(size_t) (i - d)];
                        e += v * v;
                    }
                if (e > bestE * 1.03) { bestE = e; bestD = step; bestInv = inv == 1; }
            }

        auto loudness = [n] (const std::vector<float>& x, float peak) {
            double sum = 0; int count = 1;
            for (int i = 0; i < n; ++i)
                if (std::abs (x[(size_t) i]) > 0.1f * peak) { sum += x[(size_t) i] * x[(size_t) i]; ++count; }
            return (float) Decibels::gainToDecibels (std::sqrt (sum / count));
        };
        const float subGain = jlimit (-6.0f, 6.0f, loudness (k, kp) - 3.0f - loudness (b, bp));

        set ("thresh", jlimit (-48.0f, 0.0f, Decibels::gainToDecibels (kp) - 8.0f));
        set ("sub", subGain);
        set ("delay", bestD * 0.25f);
        set ("invert", bestInv ? 1.0f : 0.0f);

        int kickAt = 0, bassAt = 0;
        while (kickAt < n - 1 && std::abs (k[(size_t) kickAt]) < 0.7f * kp) ++kickAt;
        while (bassAt < n - 1 && std::abs (b[(size_t) bassAt]) < 0.7f * bp) ++bassAt;
        const float kf = findPitch (k, kickAt + (int) (0.05 * sr), (int) (0.08 * sr), sr);
        const float bf = findPitch (b, bassAt + (int) (0.01 * sr), (int) (0.07 * sr), sr);

        auto midi = [] (float f) { return roundToInt (69 + 12 * std::log2 (f / 440.0f)); };
        auto name = [&] (float f) { return f > 0 ? MidiMessage::getMidiNoteName (midi (f), true, false, 3) + " (" + String (roundToInt (f)) + " Hz)" : String ("khong ro"); };
        info = "Da chinh xong. Kick: " + name (kf) + " | Bass: " + name (bf);
        if (kf > 0 && bf > 0)
        {
            const int diff = ((midi (kf) - midi (bf)) % 12 + 12) % 12;
            info << (diff == 0 ? " | Hop not" : diff == 7 || diff == 5 ? " | Cach quang 4/5, on"
                     : " | Lech not: thu chinh kick " + String (diff <= 6 ? -diff : 12 - diff) + " semitone");
        }
    }

    TextButton autoMix { "Auto Mix" };
    ToggleButton invert { "Dao pha sub" }, bypass { "Nghe goc" };
    Slider delay;
    std::unique_ptr<AudioProcessorValueTreeState::ButtonAttachment> invAtt, bypAtt;
    std::unique_ptr<AudioProcessorValueTreeState::SliderAttachment> delAtt;
    dsp::FFT fft { 12 };
    dsp::WindowingFunction<float> window { scopeSize, dsp::WindowingFunction<float>::hann };
    String info { "Bam Auto Mix roi phat nhac" };

    KickBass& proc;
    float shown = 0;
    ComboBox box;
    ToggleButton mono { "Mono sub" };
    Slider knob[6];
    Label label[6];
    std::unique_ptr<AudioProcessorValueTreeState::SliderAttachment> att[6];
    std::unique_ptr<AudioProcessorValueTreeState::ButtonAttachment> monoAtt;
};

AudioProcessorEditor* KickBass::createEditor() { return new Editor (*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new KickBass(); }
