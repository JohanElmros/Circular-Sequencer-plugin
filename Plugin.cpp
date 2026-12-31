#include <juce_audio_utils/juce_audio_utils.h>
using namespace juce;
constexpr int L = 4, S = 32;
static const float rateBeats[] = { 1.0f, 0.5f, 1.0f / 3, 0.25f, 0.125f };
static String id (const char* n, int l) { return n + String (l); }

struct Step { std::atomic<int> on { 0 }, pitch { 0 }; std::atomic<float> vel { 0.8f }, filt { 0.5f }; };

struct Voice {
    float phase = 0, phase2 = 0, inc = 0, env = 0, amp = 0, f1 = 0, f2 = 0, filt = 0.5f, pan = 0.5f, ramp = 0;
    int layer = 0, note = 0, gate = 0;
};

static float osc (int w, float p) {
    if (w == 0) return 2 * p - 1;
    if (w == 1) return p < 0.5f ? 0.7f : -0.7f;
    if (w == 2) return 4 * std::abs (p - 0.5f) - 1;
    return std::sin (MathConstants<float>::twoPi * p);
}

class Ringfold : public AudioProcessor {
public:
    AudioProcessorValueTreeState params;
    Step steps[L][S];
    std::atomic<int> playhead[L];

    Ringfold() : AudioProcessor (BusesProperties().withOutput ("Out", AudioChannelSet::stereo(), true)),
                 params (*this, nullptr, "p", layout()) {
        const int every[] = { 4, 3, 2, 5 };
        for (int l = 0; l < L; ++l) { playhead[l] = -1; for (int s = 0; s < S; ++s) steps[l][s].on = s % every[l] == 0; }
    }
    static AudioProcessorValueTreeState::ParameterLayout layout() {
        AudioProcessorValueTreeState::ParameterLayout p;
        const int len[] = { 16, 12, 8, 15 }, rate[] = { 3, 3, 1, 3 }, oct[] = { 0, 1, -1, 2 };
        for (int l = 0; l < L; ++l) {
            auto n = " " + String (l + 1);
            p.add (std::make_unique<AudioParameterInt> (ParameterID { id ("steps", l), 1 }, "Steps" + n, 3, S, len[l]),
                   std::make_unique<AudioParameterChoice> (ParameterID { id ("rate", l), 1 }, "Rate" + n, StringArray { "1/4", "1/8", "1/8T", "1/16", "1/32" }, rate[l]),
                   std::make_unique<AudioParameterChoice> (ParameterID { id ("wave", l), 1 }, "Wave" + n, StringArray { "Saw", "Square", "Triangle", "Sine" }, l),
                   std::make_unique<AudioParameterChoice> (ParameterID { id ("mode", l), 1 }, "Mode" + n, StringArray { "Arp", "Chord" }, l == 2 ? 1 : 0),
                   std::make_unique<AudioParameterInt> (ParameterID { id ("oct", l), 1 }, "Octave" + n, -2, 2, oct[l]),
                   std::make_unique<AudioParameterFloat> (ParameterID { id ("level", l), 1 }, "Level" + n, 0.0f, 1.0f, 0.6f),
                   std::make_unique<AudioParameterFloat> (ParameterID { id ("cut", l), 1 }, "Cutoff" + n, 0.0f, 1.0f, 0.5f),
                   std::make_unique<AudioParameterFloat> (ParameterID { id ("decay", l), 1 }, "Decay" + n, 0.05f, 3.0f, 0.4f));
        }
        return p;
    }
    float get (const char* n, int l) { return params.getRawParameterValue (id (n, l))->load(); }

    void prepareToPlay (double r, int) override { sr = r; reset(); }
    void releaseResources() override {}
    void reset() override { for (auto& v : voices) v = {}; zeromem (held, sizeof (held)); zeromem (press, sizeof (press)); restart(); beat = 0; }
    void restart() { for (int l = 0; l < L; ++l) { last[l] = std::numeric_limits<int64>::min(); playhead[l] = -1; } }

    void midi (const MidiMessage& m) {
        if (m.isNoteOn()) held[m.getNoteNumber()] = m.getFloatVelocity();
        else if (m.isNoteOff()) { held[m.getNoteNumber()] = 0; press[m.getNoteNumber()] = 0; }
        else if (m.isAftertouch()) press[m.getNoteNumber()] = m.getAfterTouchValue() / 127.0f;
        else if (m.isChannelPressure()) chanPress = m.getChannelPressureValue() / 127.0f;
        else if (m.isAllNotesOff() || m.isAllSoundOff()) zeromem (held, sizeof (held));
    }
    void trigger (int l, int64 count, int stepSamples) {
        int len = (int) get ("steps", l), i = (int) (((count % len) + len) % len);
        playhead[l] = i;
        auto& st = steps[l][i];
        if (! st.on) return;
        int notes[128], n = 0;
        for (int k = 0; k < 128; ++k) if (held[k] > 0) notes[n++] = k;
        if (n == 0) return;
        bool chord = get ("mode", l) > 0.5f;
        int first = chord ? 0 : (int) (((count % n) + n) % n);
        for (int k = first; k < (chord ? jmin (n, 8) : first + 1); ++k) {
            auto* v = &voices[0];
            for (auto& c : voices) if (c.env * c.amp < v->env * v->amp) v = &c;
            int note = jlimit (0, 127, notes[k] + 12 * (int) get ("oct", l) + st.pitch.load());
            *v = {};
            v->layer = l; v->note = notes[k]; v->env = 1; v->filt = st.filt;
            v->inc = (float) (MidiMessage::getMidiNoteInHertz (note) / sr);
            v->amp = st.vel * held[notes[k]] * (chord ? 0.6f : 1.0f);
            v->gate = (int) (stepSamples * 0.8f); v->pan = 0.2f + 0.2f * l;
        }
    }
    void processBlock (AudioBuffer<float>& buf, MidiBuffer& mb) override {
        ScopedNoDenormals nd; buf.clear();
        double bpm = 120; bool playing = false;
        if (auto* ph = getPlayHead()) if (auto pos = ph->getPosition()) {
            bpm = pos->getBpm().orFallback (120.0);
            playing = pos->getIsPlaying();
            if (playing) beat = pos->getPpqPosition().orFallback (beat);
        }
        auto it = mb.begin();
        for (int s = 0; s < buf.getNumSamples(); ++s) {
            while (it != mb.end() && (*it).samplePosition <= s) { midi ((*it).getMessage()); ++it; }
            bool any = false; for (float h : held) any = any || h > 0;
            if (any) {
                for (int l = 0; l < L; ++l) {
                    double len = rateBeats[(int) get ("rate", l)];
                    auto count = (int64) std::floor (beat / len);
                    if (count != last[l]) { last[l] = count; trigger (l, count, (int) (len * 60 / bpm * sr)); }
                }
            } else { restart(); if (! playing) beat = 0; }
            if (any || playing) beat += bpm / 60 / sr;
            float left = 0, right = 0;
            for (auto& v : voices) {
                if (v.env < 0.0001f) { v.env = 0; continue; }
                int l = v.layer;
                float x = 0.5f * (osc ((int) get ("wave", l), v.phase) + osc ((int) get ("wave", l), v.phase2));
                v.phase += v.inc; v.phase -= std::floor (v.phase);
                v.phase2 += v.inc * 1.004f; v.phase2 -= std::floor (v.phase2);
                float tone = jlimit (0.0f, 1.0f, get ("cut", l) + (v.filt - 0.5f) + 0.5f * jmax (press[v.note], chanPress));
                float hz = 80.0f * std::pow (200.0f, tone) * (0.4f + 0.6f * v.env);
                float a = jmin (0.99f, (float) (MathConstants<double>::twoPi * hz / sr));
                v.f1 += a * (x - v.f1); v.f2 += a * (v.f1 - v.f2);
                float decay = (v.gate-- > 0) ? get ("decay", l) : 0.05f;
                v.env *= std::exp (-4.0f / (decay * (float) sr));
                v.ramp = jmin (1.0f, v.ramp + 1.0f / (0.003f * (float) sr));
                float y = v.f2 * v.env * v.amp * v.ramp * get ("level", l) * 0.25f;
                left += y * (1 - v.pan); right += y * v.pan;
            }
            buf.setSample (0, s, std::tanh (left)); buf.setSample (1, s, std::tanh (right));
        }
    }
    void getStateInformation (MemoryBlock& d) override {
        auto t = params.copyState(); MemoryOutputStream o;
        for (auto& r : steps) for (auto& s : r) { o.writeInt (s.on); o.writeInt (s.pitch); o.writeFloat (s.vel); o.writeFloat (s.filt); }
        t.setProperty ("seq", o.getMemoryBlock().toBase64Encoding(), nullptr);
        if (auto x = t.createXml()) copyXmlToBinary (*x, d);
    }
    void setStateInformation (const void* d, int n) override {
        auto x = getXmlFromBinary (d, n); if (x == nullptr) return;
        auto t = ValueTree::fromXml (*x); MemoryBlock m;
        if (m.fromBase64Encoding (t["seq"].toString())) {
            MemoryInputStream in (m, false);
            for (auto& r : steps) for (auto& s : r) { s.on = in.readInt(); s.pitch = in.readInt(); s.vel = in.readFloat(); s.filt = in.readFloat(); }
        }
        params.replaceState (t);
    }
    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "Ringfold"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 3; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const String getProgramName (int) override { return {}; }
    void changeProgramName (int, const String&) override {}
private:
    Voice voices[48];
    float held[128] {}, press[128] {}, chanPress = 0;
    double sr = 44100, beat = 0;
    int64 last[L] {};
};

static const Colour colours[L] { Colour (0xffff7a6b), Colour (0xffffc857), Colour (0xff4fd1c5), Colour (0xffb39dfa) };

class Editor : public AudioProcessorEditor, private Timer {
public:
    Editor (Ringfold& r) : AudioProcessorEditor (r), p (r) {
        lane.addItemList ({ "Drag edits velocity", "Drag edits pitch", "Drag edits filter" }, 1);
        lane.setSelectedId (1); addAndMakeVisible (lane);
        const char* names[] = { "Steps", "Octave", "Level", "Cutoff", "Decay", "Rate", "Wave", "Mode" };
        for (int i = 0; i < 8; ++i) { labels[i].setText (names[i], dontSendNotification); addAndMakeVisible (labels[i]); }
        for (auto& s : knobs) { s.setSliderStyle (Slider::LinearHorizontal); s.setTextBoxStyle (Slider::TextBoxRight, false, 44, 20); addAndMakeVisible (s); }
        const char* ids[] = { "rate", "wave", "mode" };
        for (int i = 0; i < 3; ++i) { boxes[i].addItemList (static_cast<AudioParameterChoice*> (p.params.getParameter (id (ids[i], 0)))->choices, 1); addAndMakeVisible (boxes[i]); }
        setSize (860, 600); select (0); startTimerHz (30);
    }
    void select (int l) {
        sel = l;
        const char* k[] = { "steps", "oct", "level", "cut", "decay" }; const char* b[] = { "rate", "wave", "mode" };
        for (int i = 0; i < 5; ++i) { ka[i].reset(); ka[i] = std::make_unique<AudioProcessorValueTreeState::SliderAttachment> (p.params, id (k[i], l), knobs[i]); knobs[i].setColour (Slider::thumbColourId, colours[l]); }
        for (int i = 0; i < 3; ++i) { ba[i].reset(); ba[i] = std::make_unique<AudioProcessorValueTreeState::ComboBoxAttachment> (p.params, id (b[i], l), boxes[i]); }
    }
    void paint (Graphics& g) override {
        g.fillAll (Colour (0xff171b30));
        for (int l = 0; l < L; ++l) {
            int n = (int) p.get ("steps", l);
            for (int s = 0; s < n; ++s) {
                auto& st = p.steps[l][s];
                float a = MathConstants<float>::twoPi / n, r = radius (l);
                Path seg; seg.addCentredArc (300, 300, r, r, 0, a * s + 0.015f, a * (s + 1) - 0.015f, true);
                float value = lane.getSelectedId() == 1 ? st.vel.load() : lane.getSelectedId() == 2 ? (st.pitch + 12) / 24.0f : st.filt.load();
                g.setColour (colours[l].withAlpha (st.on ? 0.35f + 0.65f * value : 0.12f));
                if (p.playhead[l] == s) g.setColour (Colours::white);
                g.strokePath (seg, PathStrokeType (l == sel ? 44.0f : 36.0f));
            }
        }
        g.setColour (colours[sel]); g.setFont (22.0f);
        g.drawText ("Layer " + String (sel + 1), 230, 275, 140, 25, Justification::centred);
        g.setColour (Colours::white); g.setFont (14.0f);
        g.drawText (readout, 230, 302, 140, 20, Justification::centred);
    }
    void resized() override {
        lane.setBounds (610, 40, 230, 28);
        for (int i = 0; i < 8; ++i) {
            int y = 100 + i * 55; labels[i].setBounds (610, y, 230, 20);
            if (i < 5) knobs[i].setBounds (610, y + 22, 230, 24); else boxes[i - 5].setBounds (610, y + 22, 230, 26);
        }
    }
    void mouseDown (const MouseEvent& e) override {
        auto d = e.position - Point<float> (300, 300); step = -1; dragged = false;
        for (int l = 0; l < L; ++l) if (std::abs (d.getDistanceFromOrigin() - radius (l)) < 25) {
            select (l);
            float a = std::atan2 (d.x, -d.y); if (a < 0) a += MathConstants<float>::twoPi;
            int n = (int) p.get ("steps", l);
            step = jmin (n - 1, (int) (a / MathConstants<float>::twoPi * n));
            auto& st = p.steps[l][step];
            start = lane.getSelectedId() == 1 ? st.vel.load() : lane.getSelectedId() == 2 ? (float) st.pitch.load() : st.filt.load();
        }
    }
    void mouseDrag (const MouseEvent& e) override {
        if (step < 0 || std::abs (e.getDistanceFromDragStartY()) < 4) return;
        dragged = true; auto& st = p.steps[sel][step]; st.on = 1;
        float move = -e.getDistanceFromDragStartY() / 120.0f;
        if (lane.getSelectedId() == 2) { st.pitch = jlimit (-12, 12, roundToInt (start + move * 12)); readout = String (st.pitch.load()) + " semitones"; }
        else { float v = jlimit (0.0f, 1.0f, start + move); (lane.getSelectedId() == 1 ? st.vel : st.filt) = v; readout = String (roundToInt (v * 100)) + "%"; }
    }
    void mouseUp (const MouseEvent&) override { if (step >= 0 && ! dragged) p.steps[sel][step].on = ! p.steps[sel][step].on; readout.clear(); }
private:
    static float radius (int l) { return 260.0f - 48.0f * l; }
    void timerCallback() override { repaint(); }
    Ringfold& p;
    ComboBox lane, boxes[3]; Slider knobs[5]; Label labels[8];
    std::unique_ptr<AudioProcessorValueTreeState::SliderAttachment> ka[5];
    std::unique_ptr<AudioProcessorValueTreeState::ComboBoxAttachment> ba[3];
    int sel = 0, step = -1; bool dragged = false; float start = 0; String readout;
};
AudioProcessorEditor* Ringfold::createEditor() { return new Editor (*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Ringfold(); }
