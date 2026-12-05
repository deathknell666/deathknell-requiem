#pragma once

#include "../AudioDSPTools/dsp/ImpulseResponse.h"
#include "../AudioDSPTools/dsp/NoiseGate.h"
#include "../AudioDSPTools/dsp/dsp.h"
#include "../AudioDSPTools/dsp/wav.h"
#include "../AudioDSPTools/dsp/ResamplingContainer/ResamplingContainer.h"
#include "../NeuralAmpModelerCore/NAM/dsp.h"
#include "../NeuralAmpModelerCore/NAM/slimmable.h"

#include "Colors.h"
#include "ToneStack.h"
#include "DKEffects.h"
#include "DKAmp.h"
#include <array>
#include <atomic>
#include <memory>
#include <chrono>

#include "IPlug_include_in_plug_hdr.h"
#include "ISender.h"


namespace iplug
{
namespace igraphics
{
class IWebViewControl;
}
} // namespace iplug

const int kNumPresets = 1;
// The plugin is mono inside
constexpr size_t kNumChannelsInternal = 1;

class NAMSender : public iplug::IPeakAvgSender<>
{
public:
  NAMSender()
  : iplug::IPeakAvgSender<>(-90.0, true, 5.0f, 1.0f, 300.0f, 500.0f)
  {
  }
};

enum EParams
{
  // These need to be the first ones because I use their indices to place
  // their rects in the GUI.
  kInputLevel = 0,
  kNoiseGateThreshold,
  kToneBass,
  kToneMid,
  kToneTreble,
  kOutputLevel,
  // The rest is fine though.
  kNoiseGateActive,
  kEQActive,
  kIRToggle,
  // Input calibration
  kCalibrateInput,
  kInputCalibrationLevel,
  kOutputMode,
  kSlim,
  // Deathknell Requiem: Wraith chopper (rhythmic on/off, synced to the host tempo)
  kChopActive,
  kChopRate,
  // Deathknell Requiem: every other pedal, the EQ and the FX (one parameter per row of
  // dk::kDKParams in DKEffects.h)
  kDKFirst,
  kNumParams = kDKFirst + dk::kNumDKParams
};

const int numKnobs = 6;

enum ECtrlTags
{
  kCtrlTagModelFileBrowser = 0,
  kCtrlTagIRFileBrowser,
  kCtrlTagInputMeter,
  kCtrlTagOutputMeter,
  kCtrlTagSettingsBox,
  kCtrlTagOutputMode,
  kCtrlTagCalibrateInput,
  kCtrlTagInputCalibrationLevel,
  kCtrlTagSlimmableIcon,
  kCtrlTagSlimOverlayBackdrop,
  kCtrlTagSlimKnob,
  kNumCtrlTags
};

enum EMsgTags
{
  // These tags are used from UI -> DSP
  kMsgTagClearModel = 0,
  kMsgTagClearIR,
  kMsgTagHighlightColor,
  // The following tags are from DSP -> UI
  kMsgTagLoadFailed,
  kMsgTagLoadedModel,
  kMsgTagLoadedIR,
  kNumMsgTags
};

// Get the sample rate of a NAM model.
// Sometimes, the model doesn't know its own sample rate; this wrapper guesses 48k based on the way that most
// people have used NAM in the past.
double GetNAMSampleRate(const std::unique_ptr<nam::DSP>& model)
{
  // Some models are from when we didn't have sample rate in the model.
  // For those, this wraps with the assumption that they're 48k models, which is probably true.
  const double assumedSampleRate = 48000.0;
  const double reportedEncapsulatedSampleRate = model->GetExpectedSampleRate();
  const double encapsulatedSampleRate =
    reportedEncapsulatedSampleRate <= 0.0 ? assumedSampleRate : reportedEncapsulatedSampleRate;
  return encapsulatedSampleRate;
};

class ResamplingNAM : public nam::DSP
{
public:
  // Resampling wrapper around the NAM models
  ResamplingNAM(std::unique_ptr<nam::DSP> encapsulated, const double expected_sample_rate)
  : nam::DSP(encapsulated->NumInputChannels(), encapsulated->NumOutputChannels(), expected_sample_rate)
  , mEncapsulated(std::move(encapsulated))
  , mResampler(GetNAMSampleRate(mEncapsulated))
  {
    // Assign the encapsulated object's processing function  to this object's member so that the resampler can use it:
    auto ProcessBlockFunc = [&](NAM_SAMPLE** input, NAM_SAMPLE** output, int numFrames) {
      mEncapsulated->process(input, output, numFrames);
    };
    mBlockProcessFunc = ProcessBlockFunc;

    // Get the other information from the encapsulated NAM so that we can tell the outside world about what we're
    // holding.
    if (mEncapsulated->HasLoudness())
    {
      SetLoudness(mEncapsulated->GetLoudness());
    }
    if (mEncapsulated->HasInputLevel())
    {
      SetInputLevel(mEncapsulated->GetInputLevel());
    }
    if (mEncapsulated->HasOutputLevel())
    {
      SetOutputLevel(mEncapsulated->GetOutputLevel());
    }

    // NOTE: prewarm samples doesn't mean anything--we can prewarm the encapsulated model as it likes and be good to
    // go.
    // _prewarm_samples = 0;

    // And be ready
    int maxBlockSize = 2048; // Conservative
    Reset(expected_sample_rate, maxBlockSize);
  };

  ~ResamplingNAM() = default;

  void prewarm() override { mEncapsulated->prewarm(); };

  void process(NAM_SAMPLE** input, NAM_SAMPLE** output, const int num_frames) override
  {
    if (num_frames > mMaxExternalBlockSize)
      // We can afford to be careful
      throw std::runtime_error("More frames were provided than the max expected!");

    if (!NeedToResample())
    {
      mEncapsulated->process(input, output, num_frames);
    }
    else
    {
      mResampler.ProcessBlock(input, output, num_frames, mBlockProcessFunc);
    }
  };

  int GetLatency() const { return NeedToResample() ? mResampler.GetLatency() : 0; };

  void Reset(const double sampleRate, const int maxBlockSize) override
  {
    mExpectedSampleRate = sampleRate;
    mMaxExternalBlockSize = maxBlockSize;
    mResampler.Reset(sampleRate, maxBlockSize);

    // Allocations in the encapsulated model (HACK)
    // Stolen some code from the resampler; it'd be nice to have these exposed as methods? :)
    const double mUpRatio = sampleRate / GetEncapsulatedSampleRate();
    const auto maxEncapsulatedBlockSize = static_cast<int>(std::ceil(static_cast<double>(maxBlockSize) / mUpRatio));
    mEncapsulated->ResetAndPrewarm(sampleRate, maxEncapsulatedBlockSize);
  };

  // So that we can let the world know if we're resampling (useful for debugging)
  double GetEncapsulatedSampleRate() const { return GetNAMSampleRate(mEncapsulated); };

  nam::SlimmableModel* GetSlimmableModel() { return dynamic_cast<nam::SlimmableModel*>(mEncapsulated.get()); }
  const nam::SlimmableModel* GetSlimmableModel() const
  {
    return dynamic_cast<const nam::SlimmableModel*>(mEncapsulated.get());
  }

private:
  bool NeedToResample() const { return GetExpectedSampleRate() != GetEncapsulatedSampleRate(); };
  // The encapsulated NAM
  std::unique_ptr<nam::DSP> mEncapsulated;

  // The resampling wrapper
  dsp::ResamplingContainer<NAM_SAMPLE, 1, 12> mResampler;

  // Used to check that we don't get too large a block to process.
  int mMaxExternalBlockSize = 0;

  // This function is defined to conform to the interface expected by the iPlug2 resampler.
  std::function<void(NAM_SAMPLE**, NAM_SAMPLE**, int)> mBlockProcessFunc;
};

class NeuralAmpModeler final : public iplug::Plugin
{
public:
  struct DKFile
  {
    std::string path;
    std::string name;
    std::string type; // capture tone type (clean, crunch, ...); empty for IRs
  };
  NeuralAmpModeler(const iplug::InstanceInfo& info);
  ~NeuralAmpModeler();

  void ProcessBlock(iplug::sample** inputs, iplug::sample** outputs, int nFrames) override;
  void OnReset() override;
  void OnIdle() override;

  bool SerializeState(iplug::IByteChunk& chunk) const override;
  int UnserializeState(const iplug::IByteChunk& chunk, int startPos) override;
  bool _SerializeStateLegacy(iplug::IByteChunk& chunk) const; // the original plugin's format (unused)
  void OnUIOpen() override;
  void OnUIClose() override;
  bool OnHostRequestingSupportedViewConfiguration(int width, int height) override { return true; }

  void OnParamChange(int paramIdx) override;
  void OnParamChangeUI(int paramIdx, iplug::EParamSource source) override;
  bool OnMessage(int msgTag, int ctrlTag, int dataSize, const void* pData) override;
  // MIDI control: from the DAW (VST3) through ProcessMidiMsg, or in the standalone app from
  // the MIDI device picked in the GUI's Settings > MIDI page (raw bytes through DKMidiBytes).
  void ProcessMidiMsg(const iplug::IMidiMsg& msg) override;
  void DKMidiBytes(const unsigned char* bytes, size_t size);

private:
  // Allocates mInputPointers and mOutputPointers
  void _AllocateIOPointers(const size_t nChans);
  // Moves DSP modules from staging area to the main area.
  // Also deletes DSP modules that are flagged for removal.
  // Exists so that we don't try to use a DSP module that's only
  // partially-instantiated.
  void _ApplyDSPStaging();
  // Deallocates mInputPointers and mOutputPointers
  void _DeallocateIOPointers();
  // Fallback that just copies inputs to outputs if mDSP doesn't hold a model.
  void _FallbackDSP(iplug::sample** inputs, iplug::sample** outputs, const size_t numChannels, const size_t numFrames);
  // Sizes based on mInputArray
  size_t _GetBufferNumChannels() const;
  size_t _GetBufferNumFrames() const;
  void _InitToneStack();
  // Loads a NAM model and stores it to mStagedNAM
  // Returns an empty string on success, or an error message on failure.
  std::string _StageModel(const WDL_String& dspFile);
  // Loads an IR and stores it to mStagedIR.
  // Return status code so that error messages can be relayed if
  // it wasn't successful.
  dsp::wav::LoadReturnCode _StageIR(const WDL_String& irPath);

  bool _HaveModel() const { return this->mModel != nullptr; };
  // Prepare the input & output buffers
  void _PrepareBuffers(const size_t numChannels, const size_t numFrames);
  // Manage pointers
  void _PrepareIOPointers(const size_t nChans);
  // Copy the input buffer to the object, applying input level.
  // :param nChansIn: In from external
  // :param nChansOut: Out to the internal of the DSP routine
  void _ProcessInput(iplug::sample** inputs, const size_t nFrames, const size_t nChansIn, const size_t nChansOut);
  // Copy the output to the output buffer, applying output level.
  // :param nChansIn: In from internal
  // :param nChansOut: Out to external
  void _ProcessOutput(iplug::sample** inputs, iplug::sample** outputs, const size_t nFrames, const size_t nChansIn,
                      const size_t nChansOut);
  // Resetting for models and IRs, called by OnReset
  void _ResetModelAndIR(const double sampleRate, const int maxBlockSize);

  void _SetInputGain();
  void _SetOutputGain();
  void _ApplySlimParamToLoadedNAMs();

  // See: Unserialization.cpp
  void _UnserializeApplyConfig(nlohmann::json& config);
  // 0.7.9 and later
  int _UnserializeStateWithKnownVersion(const iplug::IByteChunk& chunk, int startPos);
  // Hopefully 0.7.3-0.7.8, but no gurantees
  int _UnserializeStateWithUnknownVersion(const iplug::IByteChunk& chunk, int startPos);

  // Deathknell Requiem web GUI (see ui/ and DKRequiemUI.h)
  void _LoadWebUI(iplug::igraphics::IWebViewControl* pWebView);
  void _OnWebMessage(const char* jsonStr);
  void _SendToWeb(const std::string& json);
  void _SendFullStateToWeb();
  void _SendFilesToWeb();
  // Folder browsing: the captures / IRs next to the loaded file, so the GUI's arrows can step through them.
  void _RefreshFileLists(bool force);
  void _StepFile(bool isModel, int delta);
  void _PickFile(bool isModel, int index);
  // Tuner and presets
  void _RunTuner();
  std::string _PresetFolder(bool create) const;
  void _SendPresetListToWeb();
  void _SavePreset(const std::string& name);
  void _LoadPreset(const std::string& name);
  bool _ApplyPresetFile(const std::string& path, nlohmann::json* pOut);
  void _ImportPreset();
  void _SendFileListToWeb(bool isModel);
  // MIDI (Settings > MIDI) and audio device info (Settings > Audio device)
  void _MidiInit();
  void _MidiCC(int cc, int value);
  void _MidiApply();
  void _MidiLoad();
  void _MidiSave() const;
  void _MidiSendToWeb();
  void _MidiOpenDevice(const std::string& name);
  std::vector<std::string> _MidiDeviceNames() const;
  void _SendAudioInfoToWeb(bool force);

  // Update all controls that depend on a model
  void _UpdateControlsFromModel();

  // Make sure that the latency is reported correctly.
  void _UpdateLatency();

  // Update level meters
  // Called within ProcessBlock().
  // Assume _ProcessInput() and _ProcessOutput() were run immediately before.
  void _UpdateMeters(iplug::sample** inputPointer, iplug::sample** outputPointer, const size_t nFrames,
                     const size_t nChansIn, const size_t nChansOut);

  // Member data

  // Input arrays to NAM
  std::vector<std::vector<iplug::sample>> mInputArray;
  // Output from NAM
  std::vector<std::vector<iplug::sample>> mOutputArray;
  // Pointer versions
  iplug::sample** mInputPointers = nullptr;
  iplug::sample** mOutputPointers = nullptr;

  // Input and output gain
  double mInputGain = 1.0;
  double mOutputGain = 1.0;

  // Noise gates
  dsp::noise_gate::Trigger mNoiseGateTrigger;
  dsp::noise_gate::Gain mNoiseGateGain;
  // The model actually being used:
  std::unique_ptr<ResamplingNAM> mModel;
  // And the IR
  std::unique_ptr<dsp::ImpulseResponse> mIR;
  // Manages switching what DSP is being used.
  std::unique_ptr<ResamplingNAM> mStagedModel;
  std::unique_ptr<dsp::ImpulseResponse> mStagedIR;
  // Flags to take away the modules at a safe time.
  std::atomic<bool> mShouldRemoveModel = false;
  std::atomic<bool> mShouldRemoveIR = false;

  std::atomic<bool> mNewModelLoadedInDSP = false;
  std::atomic<bool> mModelCleared = false;

  // Tone stack modules
  std::unique_ptr<dsp::tone_stack::AbstractToneStack> mToneStack;

  // Post-IR filters
  recursive_linear_filter::HighPass mHighPass;
  //  recursive_linear_filter::LowPass mLowPass;

  // Path to model's config.json or model.nam
  WDL_String mNAMPath;
  // Path to IR (.wav file)
  WDL_String mIRPath;

  WDL_String mHighLightColor{PluginColors::NAM_THEMECOLOR.ToColorCode()};

  std::unordered_map<std::string, double> mNAMParams = {{"Input", 0.0}, {"Output", 0.0}};

  NAMSender mInputSender, mOutputSender;

  // Web GUI state
  iplug::igraphics::IWebViewControl* mWebView = nullptr;
  bool mWebReady = false;
  std::atomic<bool> mWebFilesDirty = false;
  std::atomic<float> mWebInPeak = 0.0f;
  std::atomic<float> mWebOutPeak = 0.0f;
  // Noise gate state for the GUI: deepest gain reduction (dB, 0 = fully open) since the last send
  std::atomic<float> mWebGateGR = 0.0f;
  // Diagnostics for the GUI's footer: signal energy going into and coming out of the pre-amp pedals
  std::atomic<double> mWebPreIn = 0.0, mWebPreOut = 0.0;
  std::vector<DKFile> mModelList, mIRList;
  std::string mModelListDir, mIRListDir;
  bool mWebForceRescan = false;
  // Chopper state (audio thread only)
  double mChopPhase = 0.0; // 0..1 through one step
  double mChopGain = 1.0; // smoothed gain, so the cuts don't click
  bool mChopWasActive = false;
  // Pedals, EQ and FX (DKEffects.h)
  dk::FxChain mDK;
  // Built-in amps (one per channel), tone controls for a loaded capture, built-in cabinet
  dk::Amp mAmps[3];
  dk::CaptureTone mCaptureTone;
  dk::Cab mCab;
  int mAmpPlaying = -1;
  std::vector<iplug::sample> mDKPre, mDKCab, mDKL, mDKR, mDKAmp;
  iplug::sample* mDKPrePtr[1] = {nullptr};
  // Tuner: the audio thread writes the input (at half the sample rate) into a ring; OnIdle finds the pitch
  static constexpr size_t kTunerRingSize = 8192;
  std::vector<float> mTunerRing = std::vector<float>(kTunerRingSize, 0.0f);
  std::atomic<size_t> mTunerWrite{0};
  std::atomic<bool> mTunerOn{false};
  std::atomic<bool> mTunerMute{true};
  float mTunerHalf = 0.0f;
  bool mTunerOdd = false;
  std::chrono::steady_clock::time_point mTunerLast;
  void _ProcessChopper(iplug::sample** buffers, size_t numChannels, size_t numFrames);
  // MIDI control. The map and the incoming values are atomics: MIDI arrives on the audio thread
  // (or RtMidi's thread), and OnIdle applies it to the parameters.
  static constexpr int kMidiOff = -1;
  std::array<std::atomic<int>, 128> mMidiParam;   // parameter index learned for each CC, or kMidiOff
  std::array<std::atomic<int>, 128> mMidiMode;    // switches: 0 = toggle on each press, 1 = on while held
  std::array<std::atomic<int>, 128> mMidiPending; // latest value not yet applied, or -1
  std::array<std::atomic<int>, 128> mMidiPresses; // toggle presses not yet applied
  std::array<std::atomic<bool>, 128> mMidiDown;
  std::atomic<int> mMidiLearn{kMidiOff};          // parameter waiting for a CC (MIDI learn), or kMidiOff
  std::atomic<int> mMidiLearnMode{0};
  std::atomic<int> mMidiChannel{0};               // 0 = any channel, else 1..16
  std::atomic<bool> mMidiProgramChange{true};     // program change messages pick presets
  std::atomic<int> mMidiPCPending{-1};
  std::atomic<int> mMidiLastCC{-1};
  std::atomic<int> mMidiLastValue{0};
  std::atomic<int> mMidiLastKind{0};              // 1 = CC, 2 = program change
  std::atomic<int> mMidiSeq{0};
  int mMidiSeqSent = 0;
  std::atomic<bool> mMidiChanged{false};          // a CC was learned: save and tell the GUI
  std::string mMidiDevice = "Off";                // standalone app only
  std::shared_ptr<void> mMidiIn;                  // standalone app only: the open MIDI input (RtMidiIn)
  std::string mAudioInfoSent;
  std::chrono::steady_clock::time_point mAudioInfoLast;
  // Three amp channels (Clean, Heavy Rhythm, Lead), each with its own capture. The one that
  // plays is the "slot" parameter; switching loads that channel's capture.
  WDL_String mSlotPaths[3];
  int mActiveSlot = 1;
  void _UpdateAmpSlot();
  float mDKWindowScale = 1.0f; // Small / Medium / Large window, picked from the GUI's right-click menu
};
