#include <JuceHeader.h>
using namespace juce;

// Estilo: volume da voz sobre o beat (dB), presenca (dB), brilho (dB), ratio, reverb, saturacao
struct Style { const char* name; float over, pres, air, ratio, verb, sat; };
static const Style styles[] = {
 {"Funk",3,3,2,4,.08f,.35f},{"Trap",1,2.5f,3,4,.18f,.25f},{"Drill",1,2,2,4,.12f,.3f},{"Rap",3,2,1.5f,3.5f,.06f,.2f},
 {"R&B",2,1.5f,3,3,.25f,.12f},{"Reggaeton",2,2.5f,2.5f,4,.15f,.2f},{"Pop",3,2.5f,3,3.5f,.18f,.12f},{"K-pop",2,3,4,4,.2f,.1f},
 {"Rock",0,2.5f,1,4,.14f,.4f},{"Metal",0,3,1,5,.12f,.45f},{"Indie",1,1,1.5f,2.5f,.28f,.25f},{"MPB",4,1,2,2,.2f,.08f},
 {"Sertanejo",3,2,2.5f,3,.22f,.1f},{"Pagode/Samba",3,1.5f,2,2.5f,.16f,.1f},{"Forro/Piseiro",3,2.5f,2,3.5f,.15f,.18f},
 {"Gospel",3,2,2.5f,3,.3f,.08f},{"Reggae",2,1,1,3,.24f,.15f},{"Lo-fi",1,-1,-3,3,.2f,.4f},{"Eletronica",1,2.5f,3,4,.22f,.2f},{"Jazz/Bossa",4,.5f,1,1.8f,.18f,.05f}};

class Nemesis : public AudioProcessor {
public:
    AudioProcessorValueTreeState state;
    std::atomic<bool> capturing{false};
    std::atomic<int> captured{0};
    std::atomic<float> inLevel{0}, outLevel{0};
    AudioBuffer<float> take;   // canal 0 = voz, canal 1 = beat
    String report = "Toque a musica, clique em Analisar, espere um verso e o refrao, e clique em Mixar.";

    static AudioProcessorValueTreeState::ParameterLayout layout() {
        AudioProcessorValueTreeState::ParameterLayout l;
        auto f = [&](const char* id, float lo, float hi, float d) { l.add(std::make_unique<AudioParameterFloat>(ParameterID{id,1}, id, lo, hi, d)); };
        auto b = [&](const char* id, bool d) { l.add(std::make_unique<AudioParameterBool>(ParameterID{id,1}, id, d)); };
        StringArray names; for (auto& s : styles) names.add(s.name);
        l.add(std::make_unique<AudioParameterChoice>(ParameterID{"style",1}, "Estilo", names, 1));
        f("intensity",0,1,.65f); f("inGain",-12,24,0); f("hpf",40,160,90); f("mud",-6,0,-2); f("pres",-3,6,2);
        f("air",-4,6,2); f("thresh",-40,0,-20); f("ratio",1,8,3); f("deess",0,9,3); f("sat",0,1,.15f);
        f("verb",0,.5f,.15f); f("gate",-80,-25,-60); f("outGain",-18,18,0);
        b("onClean",true); b("onEq",true); b("onComp",true); b("onDeess",true); b("onSat",true); b("onSpace",true); b("bypass",false);
        return l;
    }
    Nemesis() : AudioProcessor(BusesProperties().withInput("Voz", AudioChannelSet::stereo(), true)
                    .withInput("Beat", AudioChannelSet::stereo(), true).withOutput("Saida", AudioChannelSet::stereo(), true)),
                state(*this, nullptr, "nemesis", layout()) {}
    float v(const char* id) const { return state.getRawParameterValue(id)->load(); }
    void set(const char* id, float x) { auto* p = state.getParameter(id); p->setValueNotifyingHost(p->convertTo0to1(x)); }

    bool isBusesLayoutSupported(const BusesLayout& l) const override {
        auto m = l.getMainOutputChannelSet();
        if (m != l.getMainInputChannelSet() || (m != AudioChannelSet::mono() && m != AudioChannelSet::stereo())) return false;
        return l.getChannelSet(true,1).size() <= 2;
    }
    void prepareToPlay(double sr, int block) override {
        rate = sr; capturing = false; captured = 0;
        take.setSize(2, (int)(sr * 30)); take.clear();
        dsp::ProcessSpec spec{sr, (uint32)block, (uint32)jmax(1, getMainBusNumOutputChannels())};
        for (auto* q : {&hpf,&mud,&pres,&air}) { *q->state = dsp::IIR::ArrayCoefficients<float>::makeAllPass(sr, 1000.0f); q->prepare(spec); }
        gate.prepare(spec); comp.prepare(spec); split.prepare(spec); split.setCutoffFrequency(5500);
        verb.prepare(spec); inG.prepare(spec); outG.prepare(spec);
        inG.setRampDurationSeconds(.05); outG.setRampDurationSeconds(.05);
        env[0] = env[1] = 0;
    }
    void releaseResources() override {}

    void processBlock(AudioBuffer<float>& buffer, MidiBuffer&) override {
        ScopedNoDenormals nd;
        auto main = getBusBuffer(buffer, true, 0);
        const int n = buffer.getNumSamples(), ch = main.getNumChannels();
        if (n == 0 || ch == 0) return;
        inLevel = main.getMagnitude(0, n);
        if (capturing) {
            int pos = captured.load(); const int len = jmin(n, take.getNumSamples() - pos);
            auto* side = getBus(true,1);
            const bool hasBeat = side != nullptr && side->isEnabled();
            auto beat = hasBeat ? getBusBuffer(buffer, true, 1) : AudioBuffer<float>();
            for (int i = 0; i < len; ++i) {
                float a = 0, b = 0;
                for (int c = 0; c < ch; ++c) a += main.getSample(c, i);
                for (int c = 0; c < beat.getNumChannels(); ++c) b += beat.getSample(c, i);
                take.setSample(0, pos + i, a / (float)ch);
                take.setSample(1, pos + i, beat.getNumChannels() > 0 ? b / (float)beat.getNumChannels() : 0.0f);
            }
            captured = pos + len;
            if (captured >= take.getNumSamples()) capturing = false;
        }
        if (v("bypass") > .5f) { outLevel = inLevel.load(); return; }

        const float k = v("intensity") / .65f;   // 65% = valores calculados
        dsp::AudioBlock<float> block(main);
        dsp::ProcessContextReplacing<float> ctx(block);
        using C = dsp::IIR::ArrayCoefficients<float>;
        auto db = [](float d) { return Decibels::decibelsToGain(d); };
        if (v("onClean") > .5f) {
            *hpf.state = C::makeHighPass(rate, v("hpf")); hpf.process(ctx);
            gate.setThreshold(v("gate")); gate.setRatio(2.5f); gate.setAttack(2); gate.setRelease(120); gate.process(ctx);
        }
        inG.setGainDecibels(v("inGain")); inG.process(ctx);
        if (v("onEq") > .5f) {
            const float top = (float)rate * .45f;
            *mud.state = C::makePeakFilter(rate, 300.0f, 1.0f, db(v("mud") * k)); mud.process(ctx);
            *pres.state = C::makePeakFilter(rate, 3500.0f, .8f, db(v("pres") * k)); pres.process(ctx);
            *air.state = C::makeHighShelf(rate, jmin(10000.0f, top), .7f, db(v("air") * k)); air.process(ctx);
        }
        if (v("onComp") > .5f) {
            const float ratio = jlimit(1.0f, 10.0f, 1.0f + (v("ratio") - 1.0f) * k);
            comp.setThreshold(v("thresh")); comp.setRatio(ratio); comp.setAttack(8); comp.setRelease(110); comp.process(ctx);
            block.multiplyBy(db(-v("thresh") * (1.0f - 1.0f / ratio) * .3f));
        }
        const bool de = v("onDeess") > .5f, sat = v("onSat") > .5f;
        const float maxCut = v("deess") * k, drive = 1.0f + v("sat") * k * 3.0f, mix = jlimit(0.0f, 1.0f, v("sat") * k);
        const float rel = std::exp(-1.0f / (float)(.06 * rate));
        for (int c = 0; c < jmin(ch, 2); ++c) {
            auto* d = main.getWritePointer(c);
            for (int i = 0; i < n; ++i) {
                float lo, hi; split.processSample(c, d[i], lo, hi);
                env[c] = jmax(std::abs(hi), env[c] * rel);
                const float over = Decibels::gainToDecibels(env[c]) + 28.0f;
                float x = lo + hi * (de ? db(-jlimit(0.0f, maxCut, over)) : 1.0f);
                if (sat) x += mix * (std::tanh(x * drive) / drive - x);
                d[i] = x;
            }
        }
        if (v("onSpace") > .5f) {
            dsp::Reverb::Parameters p; p.roomSize = .55f; p.damping = .5f; p.width = 1; p.dryLevel = .5f;
            p.wetLevel = jlimit(0.0f, .5f, v("verb") * k) * .5f;
            verb.setParameters(p); verb.process(ctx);
        }
        outG.setGainDecibels(v("outGain")); outG.process(ctx);
        for (int c = 0; c < ch; ++c) {   // protecao contra clipping
            auto* d = main.getWritePointer(c);
            for (int i = 0; i < n; ++i) { const float a = std::abs(d[i]); if (a > .8f) d[i] = std::copysign(.8f + .19f * std::tanh((a - .8f) / .19f), d[i]); }
        }
        outLevel = main.getMagnitude(0, n);
    }

    // Roda na thread da interface, nunca na de audio
    void mix() {
        capturing = false;
        const int len = captured.load(), N = 4096;
        dsp::FFT fft(12); dsp::WindowingFunction<float> win((size_t)N, dsp::WindowingFunction<float>::hann);
        std::vector<float> a((size_t)N * 2), b((size_t)N * 2), levels;
        std::vector<double> pv((size_t)N / 2), pb((size_t)N / 2);
        double voice = 0, beat = 0; int used = 0;
        for (int s = 0; s + N <= len; s += N) {
            const float r = take.getRMSLevel(0, s, N), rb = take.getRMSLevel(1, s, N);
            levels.push_back(Decibels::gainToDecibels(r, -100.0f));
            if (levels.back() < -48) continue;
            voice += r * r; beat += rb * rb; ++used;
            std::fill(a.begin(), a.end(), 0.0f); std::fill(b.begin(), b.end(), 0.0f);
            std::copy_n(take.getReadPointer(0, s), N, a.begin()); std::copy_n(take.getReadPointer(1, s), N, b.begin());
            win.multiplyWithWindowingTable(a.data(), (size_t)N); win.multiplyWithWindowingTable(b.data(), (size_t)N);
            fft.performFrequencyOnlyForwardTransform(a.data()); fft.performFrequencyOnlyForwardTransform(b.data());
            for (size_t i = 0; i < pv.size(); ++i) { pv[i] += a[i] * a[i]; pb[i] += b[i] * b[i]; }
        }
        if (used < 10) { report = "Ouvi pouca voz. Confira o sinal, toque a musica e clique em Analisar de novo."; return; }
        auto band = [&](const std::vector<double>& p, double lo, double hi) {
            double sum = 0; int c = 0;
            for (size_t i = 0; i < p.size(); ++i) { const double hz = (double)i * rate / N; if (hz >= lo && hz < hi) { sum += p[i]; ++c; } }
            return (float)(10.0 * std::log10(sum / jmax(1, c) + 1e-12));
        };
        std::sort(levels.begin(), levels.end());
        const float noise = levels[levels.size() / 20];
        const float vDb = (float)(10 * std::log10(voice / used)), bDb = (float)(10 * std::log10(beat / used + 1e-12));
        const float p = band(pv,2000,5000);
        const float mudX = band(pv,200,400) - p, sibX = band(pv,5000,9000) - p, airX = band(pv,10000,18000) - p, low = band(pv,30,80) - p;
        const bool hasBeat = bDb > -50;
        const auto& st = styles[(int)v("style")];

        const float inGain = jlimit(-12.0f, 24.0f, -18.0f - vDb);
        const float mudCut = -jlimit(0.0f, 5.0f, (mudX - 12.0f) * .4f);
        const float deess = jlimit(1.0f, 8.0f, 4.0f + (sibX + 8.0f) * .4f);
        const float airDb = jlimit(-4.0f, 6.0f, st.air + (airX < -22 ? 1.5f : airX > -10 ? -1.5f : 0.0f));
        float masking = 0;   // beat cobrindo a presenca da voz
        if (hasBeat) masking = jlimit(0.0f, 2.5f, ((band(pb,2000,5000) - p) + 6.0f) * .25f);
        const float hp = low > 5 ? 115.0f : 90.0f;
        const float out = hasBeat ? jlimit(-18.0f, 18.0f, bDb + st.over + 18.0f) : 0.0f;

        set("inGain", inGain); set("hpf", hp); set("mud", mudCut); set("pres", st.pres + masking); set("air", airDb);
        set("thresh", -21); set("ratio", st.ratio); set("deess", deess); set("sat", st.sat); set("verb", st.verb);
        set("gate", jlimit(-80.0f, -30.0f, noise + 6.0f)); set("outGain", out); set("bypass", 0);

        report = String("Estilo: ") + st.name + "\nGanho de entrada: " + String(inGain,1) + " dB"
            + "\nGraves cortados abaixo de " + String((int)hp) + " Hz"
            + "\nLama (300 Hz): " + String(mudCut,1) + " dB"
            + "\nPresenca: " + String(st.pres + masking,1) + " dB" + (masking > 0 ? " (abrindo espaco no beat)" : "")
            + "\nBrilho: " + String(airDb,1) + " dB\nCompressor " + String(st.ratio,1) + ":1, De-esser ate " + String(deess,1) + " dB"
            + (hasBeat ? "\nVolume ajustado ao beat: " + String(out,1) + " dB" : String("\nBEAT NAO DETECTADO: ligue o sidechain."));
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "Nemesis"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 2; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const String getProgramName(int) override { return {}; }
    void changeProgramName(int, const String&) override {}
    void getStateInformation(MemoryBlock& m) override { if (auto x = state.copyState().createXml()) copyXmlToBinary(*x, m); }
    void setStateInformation(const void* d, int s) override { if (auto x = getXmlFromBinary(d, s)) state.replaceState(ValueTree::fromXml(*x)); }
private:
    using Filter = dsp::ProcessorDuplicator<dsp::IIR::Filter<float>, dsp::IIR::Coefficients<float>>;
    Filter hpf, mud, pres, air;
    dsp::NoiseGate<float> gate; dsp::Compressor<float> comp; dsp::LinkwitzRileyFilter<float> split;
    dsp::Reverb verb; dsp::Gain<float> inG, outG;
    float env[2]{}; double rate = 44100;
};

static const Colour blue{0xff2f6bff}, ice{0xff9cc0ff}, panel{0xff0a0d14}, edge{0xff1b2540};

class Editor : public AudioProcessorEditor, private Timer {
public:
    explicit Editor(Nemesis& n) : AudioProcessorEditor(n), proc(n) {
        for (auto& s : styles) style.addItem(s.name, style.getNumItems() + 1);
        addAndMakeVisible(style);
        styleLink = std::make_unique<AudioProcessorValueTreeState::ComboBoxAttachment>(n.state, "style", style);
        amount.setSliderStyle(Slider::LinearHorizontal); amount.setTextBoxStyle(Slider::NoTextBox, false, 0, 0);
        addAndMakeVisible(amount);
        amountLink = std::make_unique<AudioProcessorValueTreeState::SliderAttachment>(n.state, "intensity", amount);
        auto& lf = getLookAndFeel();
        lf.setColour(TextButton::buttonColourId, panel); lf.setColour(TextButton::buttonOnColourId, Colour(0xff17367f));
        lf.setColour(ComboBox::backgroundColourId, panel); lf.setColour(ComboBox::outlineColourId, edge);
        lf.setColour(Slider::trackColourId, blue); lf.setColour(Slider::thumbColourId, ice); lf.setColour(Slider::backgroundColourId, edge);
        for (auto* b : {&analyse,&mixer,&before}) addAndMakeVisible(b);
        before.setClickingTogglesState(true);
        links.add(new AudioProcessorValueTreeState::ButtonAttachment(n.state, "bypass", before));
        analyse.onClick = [this] { proc.captured = 0; proc.capturing = true; proc.report = "Ouvindo... deixe a musica tocar e depois clique em Mixar."; };
        mixer.onClick = [this] { proc.mix(); repaint(); };
        const char* ids[] = {"onClean","onEq","onComp","onDeess","onSat","onSpace"};
        const char* labels[] = {"Limpeza","EQ","Compressor","De-esser","Saturacao","Espaco"};
        for (int i = 0; i < 6; ++i) {
            auto* t = chain.add(new TextButton(labels[i])); t->setClickingTogglesState(true); addAndMakeVisible(t);
            links.add(new AudioProcessorValueTreeState::ButtonAttachment(n.state, ids[i], *t));
        }
        setSize(940, 640); startTimerHz(30);
    }
    ~Editor() override { stopTimer(); }
    void resized() override {
        style.setBounds(28, 26, 180, 34); before.setBounds(792, 26, 120, 34);
        analyse.setBounds(40, 430, 150, 46); mixer.setBounds(440, 430, 150, 46);
        analyse.setTopLeftPosition(148, 448); mixer.setTopLeftPosition(332, 448);
        amount.setBounds(150, 516, 330, 24);
        for (int i = 0; i < chain.size(); ++i) chain[i]->setBounds(28 + i * 148, 562, 140, 44);
    }
    void paint(Graphics& g) override {
        g.fillAll(Colour(0xff020306));
        const float pulse = .5f - .5f * std::cos(phase);   // acende e apaga devagar
        const Point<float> c(315, 220);
        auto glow = [&](float cx, float cy, float rx, float ry, float alpha) {
            Graphics::ScopedSaveState s(g);
            g.addTransform(AffineTransform::scale(1.0f, ry / rx, cx, cy));
            g.setGradientFill(ColourGradient(blue.withAlpha(alpha), cx, cy, blue.withAlpha(0.0f), cx + rx, cy, true));
            g.fillEllipse(cx - rx, cy - rx, rx * 2, rx * 2);
        };
        glow(c.x, c.y + 165, 270, 90, .2f + .65f * pulse);
        glow(c.x, c.y + 40, 210, 190, .1f + .2f * pulse);
        g.setColour(Colour(0xff03050a)); g.fillEllipse(c.x - 135, c.y - 135, 270, 270);
        g.setColour(blue.withAlpha(.35f + .5f * pulse)); g.drawEllipse(c.x - 135, c.y - 135, 270, 270, 2.5f);
        g.setColour(edge); g.drawEllipse(c.x - 148, c.y - 148, 296, 296, 1.0f);
        Path mark;   // lamina em forma de V
        mark.startNewSubPath(c.x - 92, c.y - 84); mark.lineTo(c.x - 22, c.y - 52); mark.lineTo(c.x, c.y - 24);
        mark.lineTo(c.x + 22, c.y - 52); mark.lineTo(c.x + 92, c.y - 84); mark.lineTo(c.x, c.y - 2); mark.closeSubPath();
        g.setColour(ice.withAlpha(.6f + .4f * pulse)); g.fillPath(mark);
        g.setColour(Colours::white); g.setFont(Font(FontOptions(36.0f, Font::bold)).withExtraKerningFactor(.22f));
        g.drawText("NEMESIS", (int)c.x - 135, (int)c.y + 18, 270, 46, Justification::centred);

        g.setColour(panel); g.fillRoundedRectangle(620, 76, 292, 464, 14);
        g.setColour(edge); g.drawRoundedRectangle(620, 76, 292, 464, 14, 1);
        g.setColour(ice); g.setFont(FontOptions(15.0f, Font::bold)); g.drawText("Ajustes", 640, 90, 250, 24, Justification::left);
        g.setColour(Colour(0xffc5cfe3)); g.setFont(FontOptions(13.0f));
        g.drawFittedText(proc.report, 640, 122, 254, 340, Justification::topLeft, 20, 1.0f);
        auto meter = [&](const char* name, float level, int y) {
            g.setColour(Colour(0xff8a97ad)); g.drawText(name, 640, y - 5, 60, 16, Justification::left);
            g.setColour(edge); g.fillRoundedRectangle(700, (float)y, 190, 6, 3);
            const float w = jlimit(0.0f, 1.0f, (Decibels::gainToDecibels(level) + 60.0f) / 60.0f);
            g.setColour(blue); g.fillRoundedRectangle(700, (float)y, 190 * w, 6, 3);
        };
        meter("Entrada", proc.inLevel, 486); meter("Saida", proc.outLevel, 514);
        g.setColour(Colour(0xff8a97ad)); g.drawText("Intensidade " + String(roundToInt(amount.getValue() * 100)) + "%", 28, 518, 120, 20, Justification::left);
    }
private:
    void timerCallback() override {
        phase += MathConstants<float>::twoPi / (30.0f * 4.5f);
        if (phase > MathConstants<float>::twoPi) phase -= MathConstants<float>::twoPi;
        analyse.setButtonText(proc.capturing ? "Ouvindo " + String((int)(proc.captured / jmax(1.0, proc.getSampleRate()))) + "s" : String("Analisar"));
        mixer.setEnabled(proc.captured > 0);
        before.setButtonText(before.getToggleState() ? "Original" : "Com Nemesis");
        repaint();
    }
    Nemesis& proc;
    ComboBox style; Slider amount; float phase = 0;
    TextButton analyse{"Analisar"}, mixer{"Mixar"}, before{"Com Nemesis"};
    OwnedArray<TextButton> chain;
    std::unique_ptr<AudioProcessorValueTreeState::ComboBoxAttachment> styleLink;
    std::unique_ptr<AudioProcessorValueTreeState::SliderAttachment> amountLink;
    OwnedArray<AudioProcessorValueTreeState::ButtonAttachment> links;
};
AudioProcessorEditor* Nemesis::createEditor() { return new Editor(*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Nemesis(); }
