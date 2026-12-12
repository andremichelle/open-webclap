#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "SpectralEngine.h"
#include "UiHistory.h"
#ifdef SPECTRALSTRETCH_UI
#include "web_display.h"
#endif

class SpectralStretchAudioProcessor : public juce::AudioProcessor,
                                     private juce::Timer
{
public:
    static const char* version;

    SpectralStretchAudioProcessor();
    ~SpectralStretchAudioProcessor() override = default;

    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;

    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;
    using juce::AudioProcessor::processBlock;
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    // The fresh SpectralStretch UI is a real editor: the host
    // creates it and the plugin reports hasEditor() == true. The editor
    // is built from Source/Ui*.{h,cpp}; the engine is untouched.
    juce::AudioProcessorEditor* createEditor() override;
    #if SPECTRALSTRETCH_HEADLESS
    bool hasEditor() const override { return false; }
#else
    bool hasEditor() const override { return true; }
#endif

    const juce::String getName() const override { return JucePlugin_Name; }

    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& destData) override;
    void setStateInformation (const void* data, int sizeInBytes) override;

    juce::AudioProcessorValueTreeState apvts;

    // ---- Read-only status for the editor (HEADER readout) ----
    // Thin const forwards of the engine's existing getters (message thread
    // only; they take engineLock, which the audio thread holds during a
    // render block — the lock is const-correct, enter() is const). They
    // change no audio path and are not part of the frozen parameter layout.
    int getAppliedFFTSize() const;         // engine.getFFTSize()
    int getEngineHop() const;              // engine.getHopSize()
    int getEngineLatencySamples() const;   // engine.getLatencySamples()
    int getBankSize() const;               // configured partial count (2..2048, the `bankSize` choice)
    // The hop divisor choice index (0 = Fine N/64, 1 = Normal N/32, 2 = Coarse N/16)
    // the engine is currently prepared with. Message-thread readout/seam, like appliedFftIndex.
    int getAppliedHopIndex() const noexcept { return appliedHopIndex; }

    // Read-only view of the `interpolationMode` choice, the per-partial
    // Interpolation: 0 = Hold (default), 1 = Linear, 2 = Cubic. The
    // spectrograph always draws cubic and no longer reads this; nothing writes the parameter.
    int getInterpolationModeIndex() const;

    // One-line ASCII tooltip for a parameter ID (display metadata
    // only; the editor applies it to the bound control and its name label).
    static juce::String getParameterTooltip (const juce::String& parameterID);

    // ---- Read-only live-spectrum + playhead snapshot for the editor ----
    // (in). The single
    // lock-serialised read both displays use: takes engineLock (the audio
    // thread holds it during a render block) and returns a copy of the
    // engine's live analysis state — the spectrum plus the
    // playhead fields and the last 2.0 s of the input history.
    // Both engine getters (takeSpectrumView / extendWithPlayhead) are
    // const pure reads — no writes, no behaviour change, no audio-path
    // involvement.
    ss::SpectrumView getEngineSpectrumView() const;

    // UI-only waveform history: the decimated input/wet envelopes
    // over the whole 30 s horizon plus the recent high-resolution rings used
    // by the live Follow window. Filled from processBlock without changing
    // the audio output; read by UiWaveform on the message thread. The playhead
    // / writeCount fields are taken from the engine (cheap metadata read, no
    // history copy). Never blocks the audio thread.
    ss::WaveSnapshot getWaveformSnapshot() const;

    // Lightweight 60 Hz playhead metadata (no history/spectrum copy), so the
    // waveform can move its follow window and full-buffer scroll every display tick while
    // the full snapshot stays on the 20 Hz data tick.
    ss::PlaybackInfo getPlaybackInfo() const;

    // Live 60 Hz Follow window: under ONE engine lock, read the playhead
    // metadata and copy the mono input history centred on that same readPos. The copy
    // covers the returned live span plus 25 %, so the drawn window never leaves it.
    // `monoOut` is reused by the caller (no per-tick allocation of the output vector).
    // Const pure read: copyHistoryAt() is a const read, no DSP state is touched.
    // `wetOut`, when supplied, is the same-range live WET copy (lock-free
    // wet-ring read; positions ahead of the playhead are quiet_NaN). Reused by the
    // caller, never allocated per tick.
    ss::FollowWindowInfo getFollowWindow (std::vector<float>& monoOut,
                                          std::vector<float>* wetOut = nullptr) const;

    // FREE RUN is the only mode where a manual locate is meaningful (when the
    // host transport is following, the host owns the playhead). The waveform checks this
    // before a click and shows a warning instead of seeking.
    bool isFreeRunning() const noexcept;
    // True while the plugin follows the host transport (FREE RUN off, a host position is
    // present and the transport has played). The spectrograph then maps its columns to the
    // host time (latency-corrected) so the drawn held steps match the audible wet; free-run
    // keeps the analysis/content-time mapping.
    bool isTransportFollowing() const noexcept
    {
#ifdef SPECTRALSTRETCH_UI
        return webdisplay::transportFollowing();
#else
        return transportFollowing.load (std::memory_order_acquire);
#endif
    }
    // Audible locate to an absolute input sample (clamped to the retained history).
    // Returns false when FREE RUN is off. Fades the wet in from silence after the jump.
    bool requestSeekToSample (int64_t sample);

    // Drain the engine's hop-rate partial tap into `out` (appends; the caller
    // reuses/clears the vector). Returns true when the engine epoch changed. `isSeek`, when
    // supplied, is set to true for a seek epoch (keep the stored history) and false for a
    // prepare / FFT change (clear it). Takes engineLock; the audio thread holds it during a
    // render block, so this is the same safe read as getEngineSpectrumView() but copies only
    // the new partial frames.
    bool collectPartialFrames (std::vector<ss::PartialLineView>& out, bool* isSeek = nullptr);

    // Cheap UI data revision: bumped once per processBlock (and on
    // prepare), so the displays can decide whether their cached snapshot is
    // stale WITHOUT copying it. 60 Hz paints compare this atomic; the actual
    // history/spectrum copies happen only on the 20 Hz data tick.
    uint64_t getUiDataRevision() const noexcept
    {
        return uiDataRevision.load (std::memory_order_acquire);
    }

    // Monotonic UI-only reset counter: one bump on prepareToPlay (the history is
    // cleared) and one on each committed FFT/hop change (the history is kept).
    // The waveform compares it on the display tick so a reset's WARMING UP state
    // reaches the screen on the next frame, not on the next 20 Hz data sample.
    uint64_t getUiResetEpoch() const noexcept
    {
        return uiResetEpoch.load (std::memory_order_acquire);
    }

    // Test-only seam: adds a deliberate sample offset to the wet
    // ring tag, so gui_tests can prove the A/B alignment gate fails when B is
    // mis-tagged (default 0; UI display data only, never the audio path).
    void setWetTagOffsetForTest (int64_t samples) noexcept
    {
        wetTagOffset.store (samples, std::memory_order_relaxed);
    }

private:
    static juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout();

    // Cached raw parameter pointers (no string lookups on the audio thread)
    std::atomic<float>* enabledParam   = nullptr;
    std::atomic<float>* speedParam     = nullptr;
    std::atomic<float>* pitchParam     = nullptr;
    std::atomic<float>* formantParam   = nullptr;
    std::atomic<float>* cloneAmountParam = nullptr;
    std::atomic<float>* cloneShiftParam  = nullptr;
    std::atomic<float>* cloneSpreadParam = nullptr;
    std::atomic<float>* refractorParam = nullptr;
    std::atomic<float>* seedParam      = nullptr;
    std::atomic<float>* bankSizeParam  = nullptr;
    std::atomic<float>* mixParam       = nullptr;
    std::atomic<float>* gainParam      = nullptr;
    std::atomic<float>* residualParam  = nullptr;
    std::atomic<float>* fftSizeParam     = nullptr;
    std::atomic<float>* hopSizeParam     = nullptr;   // N/64, N/32, N/16
    std::atomic<float>* interpolationModeParam = nullptr;
    std::atomic<float>* pitchQuantParam  = nullptr;   // pitch grid dial 0..100 %
    std::atomic<float>* timeQuantParam   = nullptr;   // hold division index 0..12 (0 = Off)
    std::atomic<float>* releaseParam     = nullptr;
    std::atomic<float>* pluckAmountParam = nullptr;   // pluck depth
    std::atomic<float>* pluckCurveParam  = nullptr;   // 0 = Fade, 1 = Linger
    std::atomic<float>* cutoffParam      = nullptr;   // spectral gate
    std::atomic<float>* balanceParam     = nullptr;   // weak/strong crossfade
    std::atomic<float>* combSweepParam   = nullptr;   // spectral comb
    std::atomic<float>* combNotchesParam = nullptr;   // comb frequency spacing (Int)
    std::atomic<float>* combRateParam    = nullptr;   // comb sweep rate
    std::atomic<float>* blurAmountParam  = nullptr;   // harmonic blur depth
    std::atomic<float>* blurWidthParam   = nullptr;   // blur width (Float, even 2..8)
    std::atomic<float>* blurTensionParam = nullptr;   // top/bottom tension
    std::atomic<float>* spectralTiltParam = nullptr;
    std::atomic<float>* phaseDecorrelationParam = nullptr;
    std::atomic<float>* sineLimiterThresholdParam = nullptr;
    std::atomic<float>* freeRunningParam = nullptr;   // ignore host transport
    std::atomic<float>* resetPlayheadParam = nullptr; // edge-triggered seek to latest

    ss::SpectralEngine engine;
    int preparedChannels = 2;
    double preparedSampleRate = 48000.0;   // live Follow span sizing
    bool synthRunning = false;

    // UI-side wet/input history (see UiHistory.h). The wet sample is
    // tagged in processBlock with SpectralEngine::getReadPos() read BEFORE
    // renderSample(); there is deliberately NO processor-side playhead mirror
    // (it drifted across the resetSynth in commitFftChange() and after the
    // far-clamp reset).
    ss::UiWaveHistory uiHistory;
    std::atomic<int64_t> wetTagOffset { 0 };   // test seam, default 0
    std::atomic<uint64_t> uiDataRevision { 0 }; // one relaxed bump per block

    // UI-only reset/warm signal (see WaveSnapshot::resetEpoch). prepareToPlay
    // clears the history and does not need a hold; a committed FFT/hop change
    // keeps it, so it sets warmUntilWrite to one second of input time past the
    // write head at the commit. The audio path never reads these.
    std::atomic<uint64_t> uiResetEpoch { 0 };
    std::atomic<int64_t> uiWarmUntilWrite { 0 };
    static constexpr double kWarmHoldSeconds = 1.0;

    // Reader side of the engine's hop-rate partial tap. Guarded by
    // engineLock; only the message thread touches these fields.
    uint64_t partialFrameCursor = 0;
    uint64_t partialEpochSeen = 0;

    // Host transport follow (freeRunning == false). State is only
    // touched on the audio thread (processBlock). A missing playhead / missing
    // position — or a transport that has never reported playing — means
    // "free-run", exactly today's behaviour.
    bool transportWasPlaying = false;   // isPlaying seen on the previous transport block
    bool transportHasPlayed = false;    // the host has reported playing since prepare/off
    bool transportHasPosition = false;  // lastHostSamples is valid
    int64_t transportLastSamples = 0;   // last host time in samples
    std::atomic<bool> transportFollowing { false };   // display: host-time mapping active

    // resetPlayhead is a momentary trigger: a 0.5 crossing in either direction seeks
    // the playhead to the latest legal input. Audio-thread-only edge memory, seeded from
    // the parameter in prepareToPlay so a restored value of 1 does not seek on load.
    bool resetPlayheadLast = false;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> wetGateSmoothed;

    // FFT-size changes are applied on the message thread (Timer), never on the audio thread.
    void timerCallback() override;
    juce::CriticalSection engineLock;   // excludes the audio thread while the engine is re-prepared
    int appliedFftIndex = -1;           // fftSize choice index the engine is currently prepared with
    int appliedHopIndex = -1;           // hopSize choice index the engine is currently prepared with
    bool prepared = false;

    static const juce::StringArray bankSizeChoices;

    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> speedSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> pitchSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> formantSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> cloneAmountSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> cloneShiftSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> cloneSpreadSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> refractorSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> mixSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> enableSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Multiplicative> gainSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> releaseSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> pluckAmountSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> cutoffSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> balanceSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> combSweepSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> combRateSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> blurAmountSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> blurTensionSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> spectralTiltSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> phaseDecorrelationSmoothed;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> sineLimiterThresholdSmoothed;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (SpectralStretchAudioProcessor)
};
