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
    SpinLock previewLock;
    AudioBuffer<float> preview;
    int previewPos = 0;
    void play (AudioBuffer<float>& b)
    {
        const SpinLock::ScopedLockType l (previewLock);
        std::swap (preview, b); previewPos = 0;
    }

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
        {
            const SpinLock::ScopedTryLockType l (previewLock);
            if (l.isLocked())
                for (int i = 0; i < main.getNumSamples() && previewPos < preview.getNumSamples(); ++i, ++previewPos)
                    for (int c = 0; c < 2; ++c)
                        main.addSample (c, i, preview.getSample (0, previewPos));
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


// ---------- Stage 3: find samples that fit the kick ----------
struct Sound { std::vector<float> raw, low; float pitch = 0, seconds = 0, lowShare = 0, bodyShare = 0; };

static bool loadSound (const File& f, double rate, Sound& s)
{
    AudioFormatManager fm; fm.registerBasicFormats();
    std::unique_ptr<AudioFormatReader> r (fm.createReaderFor (f));
    if (r == nullptr || r->lengthInSamples < 256) return false;
    const int n = (int) jmin (r->lengthInSamples, (int64) (r->sampleRate * 3.0));
    AudioBuffer<float> in (2, n);
    r->read (&in, 0, n, 0, true, true);
    in.addFrom (0, 0, in, 1, 0, n); in.applyGain (0, 0, n, 0.5f);
    const double ratio = r->sampleRate / rate;
    const int m = (int) ((n - 8) / ratio);
    s.raw.assign ((size_t) m, 0.0f);
    LagrangeInterpolator ip;
    ip.process (ratio, in.getReadPointer (0), s.raw.data(), m);
    s.low = s.raw;
    for (int pass = 0; pass < 2; ++pass)
    {
        IIRFilter lp; lp.setCoefficients (IIRCoefficients::makeLowPass (rate, 180.0));
        lp.processSamples (s.low.data(), m);
    }
    float peak = 0; double all = 1.0e-9, lows = 0;
    for (int i = 0; i < m; ++i)
    {
        peak = jmax (peak, std::abs (s.raw[(size_t) i]));
        all += s.raw[(size_t) i] * s.raw[(size_t) i]; lows += s.low[(size_t) i] * s.low[(size_t) i];
    }
    int last = 0;
    for (int i = 0; i < m; ++i) if (std::abs (s.raw[(size_t) i]) > 0.05f * peak) last = i;
    s.seconds = (float) (last / rate);
    s.lowShare = (float) jmin (1.0, lows / all);
    {
        auto body = s.raw;
        IIRFilter lp; lp.setCoefficients (IIRCoefficients::makeLowPass (rate, 500.0));
        lp.processSamples (body.data(), m);
        double e = 0;
        for (float v : body) e += v * v;
        s.bodyShare = (float) jmin (1.0, e / all);
    }
    s.pitch = findPitch (s.low, (int) (0.05 * rate), (int) (0.08 * rate), rate);
    return peak > 0.001f;
}

static String noteName (float hz)
{
    return hz > 0 ? MidiMessage::getMidiNoteName (roundToInt (69 + 12 * std::log2 (hz / 440.0f)), true, false, 3) : String ("?");
}

// 0..100: note match + low-end survival and length (sub), or little low end (mid)
static int rate100 (const Sound& kick, const Sound& s, bool mid, float wantedSeconds)
{
    float score = 10;
    if (kick.pitch > 0 && s.pitch > 0)
    {
        const int d = ((roundToInt (12 * std::log2 (s.pitch / kick.pitch)) % 12) + 12) % 12;
        score = d == 0 ? 40.0f : (d == 5 || d == 7) ? 28.0f : (d == 3 || d == 4 || d == 8 || d == 9) ? 10.0f : 0.0f;
    }
    if (mid) return roundToInt (score + 60.0f * (1.0f - s.lowShare));
    double both = 0, apart = 1.0e-9;
    for (size_t i = 0; i < jmin (kick.low.size(), s.low.size()); ++i)
    {
        const double a = kick.low[i], b = s.low[i];
        both += (a + b) * (a + b); apart += a * a + b * b;
    }
    score += jlimit (0.0f, 30.0f, (float) (both / apart - 0.5) * 40.0f);
    score += jmax (0.0f, 30.0f - 60.0f * std::abs (s.seconds - wantedSeconds));
    return roundToInt (score);
}

// only files named (or filed) as bass, and not loops, effects or drums
static bool looksLikeBass (const File& f, const File& root)
{
    const auto path = (root.getFileName() + "/" + f.getRelativePathFrom (root)).toLowerCase();
    const auto name = f.getFileName().toLowerCase();
    if (! (path.contains ("bass") || path.contains ("808") || name.contains ("sub"))) return false;
    for (auto* bad : { "loop", "fx", "kick", "hat", "snare", "clap", "drum", "fill", "ambian", "vocal" })
        if (name.contains (bad)) return false;
    return true;
}

class Finder : public Component, public ListBoxModel, public FileDragAndDropTarget,
               private Thread, private Timer
{
public:
    struct Hit { File file; int score; String note; };

    explicit Finder (KickBass& p) : Thread ("scan"), proc (p)
    {
        for (auto* c : std::initializer_list<Component*> { &pickKick, &pickFolder, &midMode, &back, &list })
            addAndMakeVisible (c);
        list.setModel (this);
        list.setRowHeight (30);
        back.onClick = [this] { setVisible (false); };
        midMode.onClick = [this] { scan(); };
        pickKick.onClick = [this] { choose (false); };
        pickFolder.onClick = [this] { choose (true); };
        kickFile = File (proc.params.state.getProperty ("kickFile", "").toString());
        folder = File (proc.params.state.getProperty ("folder", "").toString());
    }
    ~Finder() override { stopThread (4000); }

    void resized() override
    {
        pickKick.setBounds (20, 12, 110, 28);
        pickFolder.setBounds (140, 12, 140, 28);
        midMode.setBounds (290, 12, 150, 28);
        back.setBounds (540, 12, 100, 28);
        list.setBounds (20, 100, 620, 385);
    }
    void paint (Graphics& g) override
    {
        g.fillAll (Colour (0xff17191f));
        g.setColour (Colours::white);
        g.drawText ("Kick: " + (kickFile.existsAsFile() ? kickFile.getFileName() : String ("(keo file kick vao day)")), 20, 46, 620, 20, Justification::left);
        g.drawText (status, 20, 70, 620, 20, Justification::left);
    }

    bool isInterestedInFileDrag (const StringArray&) override { return true; }
    void filesDropped (const StringArray& files, int, int) override
    {
        const File f (files[0]);
        if (f.isDirectory()) folder = f; else kickFile = f;
        scan();
    }

    int getNumRows() override { return (int) shown.size(); }
    void paintListBoxItem (int row, Graphics& g, int w, int h, bool selected) override
    {
        if (row >= (int) shown.size()) return;
        const auto& hit = shown[(size_t) row];
        g.fillAll (selected ? Colour (0xff35506a) : Colour (0xff0e1014));
        g.setColour (Colours::white);
        g.drawText (String (hit.score) + " diem   " + hit.note + "   " + hit.file.getFileName(), 8, 0, w - 16, h, Justification::left);
    }
    var getDragSourceDescription (const SparseSet<int>& rows) override
    {
        return rows.size() > 0 && rows[0] < (int) shown.size() ? var (shown[(size_t) rows[0]].file.getFullPathName()) : var();
    }
    void listBoxItemClicked (int row, const MouseEvent&) override
    {
        Sound k, s;
        if (row >= (int) shown.size() || ! loadSound (kickFile, proc.sampleRate(), k)
            || ! loadSound (shown[(size_t) row].file, proc.sampleRate(), s)) return;
        const int n = (int) jmax (k.raw.size(), s.raw.size());
        AudioBuffer<float> mix (1, n); mix.clear();
        for (size_t i = 0; i < k.raw.size(); ++i) mix.addSample (0, (int) i, 0.6f * k.raw[i]);
        for (size_t i = 0; i < s.raw.size(); ++i) mix.addSample (0, (int) i, 0.5f * s.raw[i]);
        proc.play (mix);
    }

private:
    void choose (bool wantFolder)
    {
        chooser = std::make_unique<FileChooser> (wantFolder ? "Chon thu muc sample" : "Chon kick",
                                                 wantFolder ? folder : kickFile, wantFolder ? "" : "*.wav;*.aif;*.aiff;*.flac");
        const int flags = FileBrowserComponent::openMode
                        | (wantFolder ? FileBrowserComponent::canSelectDirectories : FileBrowserComponent::canSelectFiles);
        chooser->launchAsync (flags, [this, wantFolder] (const FileChooser& c) {
            const auto f = c.getResult();
            if (f == File()) return;
            (wantFolder ? folder : kickFile) = f;
            scan();
        });
    }
    void scan()
    {
        stopThread (4000);
        proc.params.state.setProperty ("kickFile", kickFile.getFullPathName(), nullptr);
        proc.params.state.setProperty ("folder", folder.getFullPathName(), nullptr);
        shown.clear(); list.updateContent(); repaint();
        if (! kickFile.existsAsFile() || ! folder.isDirectory()) { status = "Can chon ca kick va thu muc"; return; }
        double bpm = 130;
        if (auto* ph = proc.getPlayHead())
            if (auto pos = ph->getPosition())
                if (auto t = pos->getBpm()) bpm = jmax (40.0, *t);
        wanted = (float) (60.0 / bpm * proc.params.getRawParameterValue ("release")->load() / 100.0);
        mid = midMode.getToggleState();
        rate = proc.sampleRate();
        hits.clear(); done = 0; status = "Dang quet...";
        startThread(); startTimerHz (4);
    }
    void run() override
    {
        Sound kick;
        if (! loadSound (kickFile, rate, kick)) return;
        for (const auto& f : folder.findChildFiles (File::findFiles, true, "*.wav;*.aif;*.aiff;*.flac"))
        {
            if (threadShouldExit() || done >= 3000) return;
            Sound s;
            if (f != kickFile && looksLikeBass (f, folder) && loadSound (f, rate, s)
                && (mid ? s.bodyShare > 0.4f && s.lowShare < 0.85f : s.lowShare > 0.5f && s.pitch > 0))
            {
                const ScopedLock l (lock);
                hits.push_back ({ f, rate100 (kick, s, mid, wanted), noteName (s.pitch) });
            }
            ++done;
        }
    }
    void timerCallback() override
    {
        const bool finished = ! isThreadRunning();
        {
            const ScopedLock l (lock);
            std::stable_sort (hits.begin(), hits.end(), [] (const Hit& a, const Hit& b) { return a.score > b.score; });
            shown.assign (hits.begin(), hits.begin() + (long) jmin (hits.size(), (size_t) 10));
        }
        status = String (finished ? "Xong: " : "Dang quet: ") + String (done.load()) + " file, " + String ((int) hits.size())
                 + (mid ? " bass mid hop le" : " sub hop le") + ". Bam de nghe, keo ra FL.";
        list.updateContent(); list.repaint(); repaint();
        if (finished) stopTimer();
    }

    KickBass& proc;
    File kickFile, folder;
    TextButton pickKick { "Chon kick" }, pickFolder { "Chon thu muc" }, back { "Quay lai" };
    ToggleButton midMode { "Tim bass mid" };
    ListBox list;
    std::unique_ptr<FileChooser> chooser;
    CriticalSection lock;
    std::vector<Hit> hits, shown;
    std::atomic<int> done { 0 };
    String status { "Chon kick va thu muc sub hoac bass" };
    float wanted = 0.2f;
    double rate = 44100;
    bool mid = false;
};

class Editor : public AudioProcessorEditor, public DragAndDropContainer, private Timer
{
public:
    explicit Editor (KickBass& p) : AudioProcessorEditor (p), proc (p), finder (p)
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
        addAndMakeVisible (openFinder);
        openFinder.onClick = [this] { finder.setVisible (true); finder.toFront (false); };
        addChildComponent (finder);
        setSize (660, 500);
        startTimerHz (30);
    }

    void paint (Graphics& g) override
    {
        g.fillAll (Colour (0xff17191f));
        g.setColour (Colours::white);
        g.drawText (proc.hasKick ? "Kick: OK" : "Kick: chua co tin hieu", 230, 12, 185, 26, Justification::left);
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
        finder.setBounds (getLocalBounds());
        openFinder.setBounds (420, 12, 105, 26);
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
    bool shouldDropFilesWhenDraggedExternally (const DragAndDropTarget::SourceDetails& d,
                                               StringArray& files, bool& canMove) override
    {
        files.add (d.description.toString()); canMove = false; return true;
    }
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
    Finder finder;
    TextButton openFinder { "Tim sample" };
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
