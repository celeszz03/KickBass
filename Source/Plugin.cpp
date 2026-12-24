#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>
using namespace juce;

// name, crossover Hz, duck %, release (% of one beat)
struct Style { const char* name; float xover, depth, release; };
static const Style styles[] = {
  {"House",120,65,50}, {"Tech House",110,65,45}, {"Melodic House",120,55,65},
  {"Melodic Techno",110,75,60}, {"Techno",100,80,65}, {"Trance",120,80,45},
  {"Psy Trance",130,90,22}, {"Vinahouse",130,85,40}, {"Vinatrance",130,85,35} };

class KickBass : public AudioProcessor
{
public:
    AudioProcessorValueTreeState params;
    std::atomic<float> meter { 0.0f };
    std::atomic<bool> hasKick { false };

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

        for (int i = 0; i < main.getNumSamples(); ++i)
        {
            float k = 0;
            for (int c = 0; c < jmin (2, side.getNumChannels()); ++c)
                k = jmax (k, std::abs (kickLP.processSample (c, side.getSample (c, i))));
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
            for (int c = 0; c < 2; ++c)
                main.setSample (c, i, low[c] * subG * gain + high[c] * midG);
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
    int hold = 0;
};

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
        monoAtt = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (proc.params, "mono", mono);
        setSize (660, 250);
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
    }

    void resized() override
    {
        box.setBounds (20, 12, 190, 26);
        mono.setBounds (540, 12, 110, 26);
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
    void timerCallback() override { shown = jmax (proc.meter.load(), shown * 0.8f); repaint(); }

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
