#include <algorithm> // std::clamp, std::min
#include <cmath> // pow
#include <filesystem>
#include <iostream>
#include <utility>

#include "Colors.h"
#include "../NeuralAmpModelerCore/NAM/activations.h"
#include "../NeuralAmpModelerCore/NAM/get_dsp.h"
// clang-format off
// These includes need to happen in this order or else the latter won't know
// a bunch of stuff.
#include "NeuralAmpModeler.h"
#include "IPlug_include_in_plug_src.h"
// clang-format on
#include "architecture.hpp"

#include "NeuralAmpModelerControls.h"
#include "IWebViewControl.h"
#include "DKRequiemUI.h"
#include <fstream>
#include <cstring>
#include <sstream>
#ifndef _WIN32
#include <sys/stat.h>
#endif
#if !defined(_WIN32) && !defined(strnicmp)
#include <strings.h>
#define strnicmp strncasecmp // WDL's dirscan.h expects the Windows name
#endif
#include "dirscan.h"

#if defined(APP_API) && defined(OS_WIN)
#include <shlobj.h>
#include "RtMidi.h"
#include "resources/resource.h" // ID_PREFERENCES: the standalone app's audio settings window
extern HWND gHWND;
#endif

namespace
{
// MIDI control: which kind of control a parameter is (see the MIDI section at the end)
enum EMidiKind
{
  kMidiNotMappable = 0,
  kMidiKnob,
  kMidiSwitch,
  kMidiThreeWay
};

EMidiKind _MidiKindOf(int idx);
} // namespace

using namespace iplug;
using namespace igraphics;

const double kDCBlockerFrequency = 5.0;

// Styles
const IVColorSpec colorSpec{
  DEFAULT_BGCOLOR, // Background
  PluginColors::NAM_THEMECOLOR, // Foreground
  PluginColors::NAM_THEMECOLOR.WithOpacity(0.3f), // Pressed
  PluginColors::NAM_THEMECOLOR.WithOpacity(0.4f), // Frame
  PluginColors::MOUSEOVER, // Highlight
  DEFAULT_SHCOLOR, // Shadow
  PluginColors::NAM_THEMECOLOR, // Extra 1
  COLOR_RED, // Extra 2 --> color for clipping in meters
  PluginColors::NAM_THEMECOLOR.WithContrast(0.1f), // Extra 3
};

const IVStyle style =
  IVStyle{true, // Show label
          true, // Show value
          colorSpec,
          {DEFAULT_TEXT_SIZE + 3.f, EVAlign::Middle, PluginColors::NAM_THEMEFONTCOLOR}, // Knob label text5
          {DEFAULT_TEXT_SIZE + 3.f, EVAlign::Bottom, PluginColors::NAM_THEMEFONTCOLOR}, // Knob value text
          DEFAULT_HIDE_CURSOR,
          DEFAULT_DRAW_FRAME,
          false,
          DEFAULT_EMBOSS,
          0.2f,
          2.f,
          DEFAULT_SHADOW_OFFSET,
          DEFAULT_WIDGET_FRAC,
          DEFAULT_WIDGET_ANGLE};
const IVStyle titleStyle =
  DEFAULT_STYLE.WithValueText(IText(30, COLOR_WHITE, "Michroma-Regular")).WithDrawFrame(false).WithShadowOffset(2.f);
const IVStyle radioButtonStyle =
  style
    .WithColor(EVColor::kON, PluginColors::NAM_THEMECOLOR) // Pressed buttons and their labels
    .WithColor(EVColor::kOFF, PluginColors::NAM_THEMECOLOR.WithOpacity(0.1f)) // Unpressed buttons
    .WithColor(EVColor::kX1, PluginColors::NAM_THEMECOLOR.WithOpacity(0.6f)); // Unpressed buttons' labels

EMsgBoxResult _ShowMessageBox(iplug::igraphics::IGraphics* pGraphics, const char* str, const char* caption,
                              EMsgBoxType type)
{
#ifdef OS_MAC
  // macOS is backwards?
  return pGraphics->ShowMessageBox(caption, str, type);
#else
  return pGraphics->ShowMessageBox(str, caption, type);
#endif
}

const std::string kCalibrateInputParamName = "CalibrateInput";
const bool kDefaultCalibrateInput = false;
const std::string kInputCalibrationLevelParamName = "InputCalibrationLevel";
const double kDefaultInputCalibrationLevel = 12.0;


NeuralAmpModeler::NeuralAmpModeler(const InstanceInfo& info)
: Plugin(info, MakeConfig(kNumParams, kNumPresets))
{
  _InitToneStack();
  nam::activations::Activation::enable_fast_tanh();
  GetParam(kInputLevel)->InitGain("Input", 0.0, -20.0, 20.0, 0.1);
  GetParam(kToneBass)->InitDouble("Bass", 5.0, 0.0, 10.0, 0.1);
  GetParam(kToneMid)->InitDouble("Middle", 5.0, 0.0, 10.0, 0.1);
  GetParam(kToneTreble)->InitDouble("Treble", 5.0, 0.0, 10.0, 0.1);
  GetParam(kOutputLevel)->InitGain("Output", 0.0, -40.0, 40.0, 0.1);
  GetParam(kNoiseGateThreshold)->InitGain("Threshold", -80.0, -100.0, 0.0, 0.1);
  GetParam(kNoiseGateActive)->InitBool("NoiseGateActive", true);
  GetParam(kEQActive)->InitBool("ToneStack", true);
  GetParam(kOutputMode)->InitEnum("OutputMode", 1, {"Raw", "Normalized", "Calibrated"}); // TODO DRY w/ control
  GetParam(kIRToggle)->InitBool("IRToggle", true);
  GetParam(kCalibrateInput)->InitBool(kCalibrateInputParamName.c_str(), kDefaultCalibrateInput);
  GetParam(kInputCalibrationLevel)
    ->InitDouble(kInputCalibrationLevelParamName.c_str(), kDefaultInputCalibrationLevel, -60.0, 60.0, 0.1, "dBu");
  GetParam(kSlim)->InitDouble("Slim", 0.0, 0.0, 1.0, 0.01);
  GetParam(kChopActive)->InitBool("Chop", false);
  GetParam(kChopRate)->InitEnum("Chop rate", 5, {"1/2", "1/4", "1/4.", "1/8", "1/8T", "1/16", "1/32"});
  for (int i = 0; i < dk::kNumDKParams; i++)
  {
    const dk::DKParamDef& d = dk::kDKParams[i];
    if (d.type == dk::kSwitch)
      GetParam(kDKFirst + i)->InitBool(d.name, d.def > 0.5);
    else if (d.type == dk::kChoice3)
      GetParam(kDKFirst + i)->InitEnum(d.name, (int)d.def,
                                       i == dk::pAmpSlot   ? std::initializer_list<const char*>{"Vigil Clean", "Gravelord Heavy", "Revenant Lead"}
                                       : i == dk::pMicType ? std::initializer_list<const char*>{"Dynamic", "Ribbon", "Condenser"}
                                                           : std::initializer_list<const char*>{"+1", "+2", "Both"});
    else if (d.type == dk::kChoice6)
      GetParam(kDKFirst + i)->InitEnum(
        d.name, (int)d.def, {"4x12 Modern", "4x12 Vintage", "2x12 Open Back", "1x12 Combo", "4x10 Punch", "Loaded IR"});
    else
      GetParam(kDKFirst + i)->InitDouble(d.name, d.def, 0.0, 1.0, 0.001);
  }
  mDK.Reset(48000.0);
  mAmps[0].Init(48000.0, dk::kVigil);
  mAmps[1].Init(48000.0, dk::kGravelord);
  mAmps[2].Init(48000.0, dk::kRevenant);
  mCaptureTone.Init(48000.0);
  mCab.Init(48000.0);

  mNoiseGateTrigger.AddListener(&mNoiseGateGain);

  mMakeGraphicsFunc = [&]() {

#ifdef OS_IOS
    auto scaleFactor = GetScaleForScreen(PLUG_WIDTH, PLUG_HEIGHT) * 0.85f;
#else
    auto scaleFactor = 1.0f;
#endif

    return MakeGraphics(*this, PLUG_WIDTH, PLUG_HEIGHT, PLUG_FPS, scaleFactor);
  };

  mLayoutFunc = [&](IGraphics* pGraphics) {
    pGraphics->AttachCornerResizer(EUIResizerMode::Scale, false);
    pGraphics->AttachTextEntryControl();
    pGraphics->EnableMouseOver(true);
    pGraphics->EnableTooltips(true);
    pGraphics->EnableMultiTouch(true);

    pGraphics->LoadFont("Roboto-Regular", ROBOTO_FN);
    pGraphics->LoadFont("Michroma-Regular", MICHROMA_FN);

    const auto gearSVG = pGraphics->LoadSVG(GEAR_FN);
    const auto fileSVG = pGraphics->LoadSVG(FILE_FN);
    const auto globeSVG = pGraphics->LoadSVG(GLOBE_ICON_FN);
    const auto crossSVG = pGraphics->LoadSVG(CLOSE_BUTTON_FN);
    const auto rightArrowSVG = pGraphics->LoadSVG(RIGHT_ARROW_FN);
    const auto leftArrowSVG = pGraphics->LoadSVG(LEFT_ARROW_FN);
    const auto modelIconSVG = pGraphics->LoadSVG(MODEL_ICON_FN);
    const auto irIconOnSVG = pGraphics->LoadSVG(IR_ICON_ON_FN);
    const auto irIconOffSVG = pGraphics->LoadSVG(IR_ICON_OFF_FN);
    const auto slimIconSVG = pGraphics->LoadSVG(SLIMMABLE_ICON_FN);

    const auto backgroundBitmap = pGraphics->LoadBitmap(BACKGROUND_FN);
    const auto fileBackgroundBitmap = pGraphics->LoadBitmap(FILEBACKGROUND_FN);
    const auto inputLevelBackgroundBitmap = pGraphics->LoadBitmap(INPUTLEVELBACKGROUND_FN);
    const auto linesBitmap = pGraphics->LoadBitmap(LINES_FN);
    const auto knobBackgroundBitmap = pGraphics->LoadBitmap(KNOBBACKGROUND_FN);
    const auto switchHandleBitmap = pGraphics->LoadBitmap(SLIDESWITCHHANDLE_FN);
    const auto meterBackgroundBitmap = pGraphics->LoadBitmap(METERBACKGROUND_FN);

    const auto b = pGraphics->GetBounds();
    const auto mainArea = b.GetPadded(-20);
    const auto contentArea = mainArea.GetPadded(-10);
    const auto titleHeight = 50.0f;
    const auto titleArea = contentArea.GetFromTop(titleHeight);

    // Areas for knobs
    const auto knobsPad = 20.0f;
    const auto knobsExtraSpaceBelowTitle = 25.0f;
    const auto singleKnobPad = -2.0f;
    const auto knobsArea = contentArea.GetFromTop(NAM_KNOB_HEIGHT)
                             .GetReducedFromLeft(knobsPad)
                             .GetReducedFromRight(knobsPad)
                             .GetVShifted(titleHeight + knobsExtraSpaceBelowTitle);
    const auto inputKnobArea = knobsArea.GetGridCell(0, kInputLevel, 1, numKnobs).GetPadded(-singleKnobPad);
    const auto noiseGateArea = knobsArea.GetGridCell(0, kNoiseGateThreshold, 1, numKnobs).GetPadded(-singleKnobPad);
    const auto bassKnobArea = knobsArea.GetGridCell(0, kToneBass, 1, numKnobs).GetPadded(-singleKnobPad);
    const auto midKnobArea = knobsArea.GetGridCell(0, kToneMid, 1, numKnobs).GetPadded(-singleKnobPad);
    const auto trebleKnobArea = knobsArea.GetGridCell(0, kToneTreble, 1, numKnobs).GetPadded(-singleKnobPad);
    const auto outputKnobArea = knobsArea.GetGridCell(0, kOutputLevel, 1, numKnobs).GetPadded(-singleKnobPad);

    const auto ngToggleArea =
      noiseGateArea.GetVShifted(noiseGateArea.H()).SubRectVertical(2, 0).GetReducedFromTop(10.0f);
    const auto eqToggleArea = midKnobArea.GetVShifted(midKnobArea.H()).SubRectVertical(2, 0).GetReducedFromTop(10.0f);

    // Areas for model and IR
    const auto fileWidth = 200.0f;
    const auto fileHeight = 30.0f;
    const auto irYOffset = 38.0f;
    const auto modelArea =
      contentArea.GetFromBottom((2.0f * fileHeight)).GetFromTop(fileHeight).GetMidHPadded(fileWidth).GetVShifted(-1);
    const auto slimIconArea =
      IRECT(modelArea.R + 6.f, modelArea.MH() - 14.f, modelArea.R + 6.f + 2.f * 28.f, modelArea.MH() + 14.f);
    const auto modelIconArea = modelArea.GetFromLeft(30).GetTranslated(-40, 10);
    const auto irArea = modelArea.GetVShifted(irYOffset);
    const auto irSwitchArea = irArea.GetFromLeft(30.0f).GetHShifted(-40.0f).GetScaledAboutCentre(0.6f);

    // Areas for meters
    const auto inputMeterArea = contentArea.GetFromLeft(30).GetHShifted(-20).GetMidVPadded(100).GetVShifted(-25);
    const auto outputMeterArea = contentArea.GetFromRight(30).GetHShifted(20).GetMidVPadded(100).GetVShifted(-25);

    // Misc Areas
    const auto settingsButtonArea = CornerButtonArea(b);

    // Model loader button
    auto loadModelCompletionHandler = [&](const WDL_String& fileName, const WDL_String& path) {
      if (fileName.GetLength())
      {
        // Sets mNAMPath and mStagedNAM
        const std::string msg = _StageModel(fileName);
        // TODO error messages like the IR loader.
        if (msg.size())
        {
          std::stringstream ss;
          ss << "Failed to load NAM model. Message:\n\n" << msg;
          _ShowMessageBox(GetUI(), ss.str().c_str(), "Failed to load model!", kMB_OK);
        }
        std::cout << "Loaded: " << fileName.Get() << std::endl;
      }
    };

    // IR loader button
    auto loadIRCompletionHandler = [&](const WDL_String& fileName, const WDL_String& path) {
      if (fileName.GetLength())
      {
        mIRPath = fileName;
        const dsp::wav::LoadReturnCode retCode = _StageIR(fileName);
        if (retCode != dsp::wav::LoadReturnCode::SUCCESS)
        {
          std::stringstream message;
          message << "Failed to load IR file " << fileName.Get() << ":\n";
          message << dsp::wav::GetMsgForLoadReturnCode(retCode);

          _ShowMessageBox(GetUI(), message.str().c_str(), "Failed to load IR!", kMB_OK);
        }
      }
    };

    pGraphics->AttachBackground(BACKGROUND_FN);
    pGraphics->AttachControl(new IBitmapControl(b, linesBitmap));
    pGraphics->AttachControl(new IVLabelControl(titleArea, "DEATHKNELL REQUIEM", titleStyle));
    pGraphics->AttachControl(new ISVGControl(modelIconArea, modelIconSVG));

#ifdef NAM_PICK_DIRECTORY
    const std::string defaultNamFileString = "Select model directory...";
    const std::string defaultIRString = "Select IR directory...";
#else
    const std::string defaultNamFileString = "Select model...";
    const std::string defaultIRString = "Select IR...";
#endif
    // Getting started page listing additional resources
    const char* const getUrl = "https://www.neuralampmodeler.com/users#comp-marb84o5";
    pGraphics->AttachControl(
      new NAMFileBrowserControl(modelArea, kMsgTagClearModel, defaultNamFileString.c_str(), "nam",
                                loadModelCompletionHandler, style, fileSVG, crossSVG, leftArrowSVG, rightArrowSVG,
                                fileBackgroundBitmap, globeSVG, "Get NAM Models", getUrl),
      kCtrlTagModelFileBrowser);

    auto hideSlimOverlay = [](IControl* pCaller) {
      IGraphics* ui = pCaller->GetUI();
      if (auto* backdrop = ui->GetControlWithTag(kCtrlTagSlimOverlayBackdrop))
        backdrop->Hide(true);
      if (auto* knob = ui->GetControlWithTag(kCtrlTagSlimKnob))
        knob->Hide(true);
      ui->SetAllControlsDirty();
    };
    auto showSlimOverlay = [](IControl* pCaller) {
      IGraphics* ui = pCaller->GetUI();
      if (auto* backdrop = ui->GetControlWithTag(kCtrlTagSlimOverlayBackdrop))
        backdrop->Hide(false);
      if (auto* knob = ui->GetControlWithTag(kCtrlTagSlimKnob))
        knob->Hide(false);
      ui->SetAllControlsDirty();
    };

    pGraphics
      ->AttachControl(
        new NAMSquareButtonControl(slimIconArea, DefaultClickActionFunc, slimIconSVG), kCtrlTagSlimmableIcon)
      ->SetAnimationEndActionFunction(showSlimOverlay)
      ->Hide(true);

    pGraphics->AttachControl(new ISVGSwitchControl(irSwitchArea, {irIconOffSVG, irIconOnSVG}, kIRToggle));
    pGraphics->AttachControl(
      new NAMFileBrowserControl(irArea, kMsgTagClearIR, defaultIRString.c_str(), "wav", loadIRCompletionHandler, style,
                                fileSVG, crossSVG, leftArrowSVG, rightArrowSVG, fileBackgroundBitmap, globeSVG,
                                "Get IRs", getUrl),
      kCtrlTagIRFileBrowser);
    pGraphics->AttachControl(
      new NAMSwitchControl(ngToggleArea, kNoiseGateActive, "Noise Gate", style, switchHandleBitmap));
    pGraphics->AttachControl(new NAMSwitchControl(eqToggleArea, kEQActive, "EQ", style, switchHandleBitmap));

    // The knobs
    pGraphics->AttachControl(new NAMKnobControl(inputKnobArea, kInputLevel, "", style, knobBackgroundBitmap));
    pGraphics->AttachControl(new NAMKnobControl(noiseGateArea, kNoiseGateThreshold, "", style, knobBackgroundBitmap));
    pGraphics->AttachControl(
      new NAMKnobControl(bassKnobArea, kToneBass, "", style, knobBackgroundBitmap), -1, "EQ_KNOBS");
    pGraphics->AttachControl(
      new NAMKnobControl(midKnobArea, kToneMid, "", style, knobBackgroundBitmap), -1, "EQ_KNOBS");
    pGraphics->AttachControl(
      new NAMKnobControl(trebleKnobArea, kToneTreble, "", style, knobBackgroundBitmap), -1, "EQ_KNOBS");
    pGraphics->AttachControl(new NAMKnobControl(outputKnobArea, kOutputLevel, "", style, knobBackgroundBitmap));

    // The meters
    pGraphics->AttachControl(new NAMMeterControl(inputMeterArea, meterBackgroundBitmap, style), kCtrlTagInputMeter);
    pGraphics->AttachControl(new NAMMeterControl(outputMeterArea, meterBackgroundBitmap, style), kCtrlTagOutputMeter);

    // Settings/help/about box
    pGraphics->AttachControl(new NAMCircleButtonControl(
      settingsButtonArea,
      [pGraphics](IControl* pCaller) {
        pGraphics->GetControlWithTag(kCtrlTagSettingsBox)->As<NAMSettingsPageControl>()->HideAnimated(false);
      },
      gearSVG));

    pGraphics
      ->AttachControl(new NAMSettingsPageControl(b, backgroundBitmap, inputLevelBackgroundBitmap, switchHandleBitmap,
                                                 crossSVG, style, radioButtonStyle),
                      kCtrlTagSettingsBox)
      ->Hide(true);

    const auto slimKnobArea = b.GetCentredInside(100.f, NAM_KNOB_HEIGHT + 24.f);
    pGraphics->AttachControl(new NAMSlimOverlayBackdropControl(b, hideSlimOverlay), kCtrlTagSlimOverlayBackdrop)
      ->Hide(true);
    pGraphics
      ->AttachControl(new NAMKnobControl(slimKnobArea, kSlim, "Slim", style, knobBackgroundBitmap), kCtrlTagSlimKnob)
      ->Hide(true);

    pGraphics->ForAllControlsFunc([](IControl* pControl) {
      pControl->SetMouseEventsWhenDisabled(true);
      pControl->SetMouseOverWhenDisabled(true);
    });

    // pGraphics->GetControlWithTag(kCtrlTagOutNorm)->SetMouseEventsWhenDisabled(false);
    // pGraphics->GetControlWithTag(kCtrlTagCalibrateInput)->SetMouseEventsWhenDisabled(false);

    // Deathknell Requiem GUI: our HTML interface covers the whole window and talks to the engine.
    // The original controls above stay attached underneath so the rest of the code keeps working.
    mWebReady = false;
    mWebView = new IWebViewControl(
      b, true, [this](IWebViewControl* pWebView) { _LoadWebUI(pWebView); },
      [this](IWebViewControl* pWebView, const char* json) { _OnWebMessage(json); });
    pGraphics->AttachControl(mWebView);
  };

  _MidiInit();
}

NeuralAmpModeler::~NeuralAmpModeler()
{
  mMidiIn.reset(); // stop MIDI input before anything it touches goes away
  _DeallocateIOPointers();
}

void NeuralAmpModeler::ProcessBlock(iplug::sample** inputs, iplug::sample** outputs, int nFrames)
{
  const size_t numChannelsExternalIn = (size_t)NInChansConnected();
  const size_t numChannelsExternalOut = (size_t)NOutChansConnected();
  const size_t numChannelsInternal = kNumChannelsInternal;
  const size_t numFrames = (size_t)nFrames;
  const double sampleRate = GetSampleRate();

  // Disable floating point denormals
  std::fenv_t fe_state;
  std::feholdexcept(&fe_state);
  disable_denormals();

  _PrepareBuffers(numChannelsInternal, numFrames);
  // Input is collapsed to mono in preparation for the NAM.
  _ProcessInput(inputs, numFrames, numChannelsExternalIn, numChannelsInternal);
  _ApplyDSPStaging();
  const bool noiseGateActive = GetParam(kNoiseGateActive)->Value();
  const bool toneStackActive = false; // the Amp tab's own tone controls replace NAM's tone stack

  // Pedals, EQ and FX settings for this block
  {
    double dkValues[dk::kNumDKParams];
    for (int i = 0; i < dk::kNumDKParams; i++)
      dkValues[i] = GetParam(kDKFirst + i)->Value();
    mDK.SetParams(dkValues, GetTempo(), GetParam(kChopActive)->Bool());
  }
  if (mDKPre.size() < numFrames || mDKCab.size() < numFrames || mDKL.size() < numFrames || mDKR.size() < numFrames
      || mDKAmp.size() < numFrames)
  {
    mDKPre.resize(numFrames);
    mDKCab.resize(numFrames);
    mDKL.resize(numFrames);
    mDKR.resize(numFrames);
    mDKAmp.resize(numFrames);
  }

  // Noise gate trigger
  sample** triggerOutput = mInputPointers;
  if (noiseGateActive)
  {
    // The gate's SOFT/HARD switch: hard snaps shut, soft fades out more slowly
    const bool gateHard = GetParam(kDKFirst + dk::pGateHard)->Bool();
    const double time = 0.01;
    const double threshold = GetParam(kNoiseGateThreshold)->Value(); // GetParam...
    const double ratio = 0.1; // Quadratic...
    const double openTime = gateHard ? 0.005 : 0.02;
    const double holdTime = gateHard ? 0.01 : 0.05;
    const double closeTime = gateHard ? 0.05 : 0.3;
    const dsp::noise_gate::TriggerParams triggerParams(time, threshold, ratio, openTime, holdTime, closeTime);
    mNoiseGateTrigger.SetParams(triggerParams);
    mNoiseGateTrigger.SetSampleRate(sampleRate);
    triggerOutput = mNoiseGateTrigger.Process(mInputPointers, numChannelsInternal, numFrames);
    // Tell the GUI how shut the gate really is, so the Toll Gate animation follows it
    const auto gr = mNoiseGateTrigger.GetGainReductionDB();
    if (!gr.empty() && !gr[0].empty())
    {
      float deepest = 0.0f;
      for (const auto v : gr[0])
        deepest = std::min(deepest, (float)v);
      if (deepest < mWebGateGR.load())
        mWebGateGR = deepest;
    }
  }

  // Pitch, wah, Wraith fuzz and the pedals, before the amp
  std::copy(triggerOutput[0], triggerOutput[0] + numFrames, mDKPre.begin());
  mDK.ProcessPre(mDKPre.data(), numFrames);
  {
    double eIn = 0.0, eOut = 0.0;
    for (size_t s = 0; s < numFrames; s++)
    {
      eIn += triggerOutput[0][s] * triggerOutput[0][s];
      eOut += mDKPre[s] * mDKPre[s];
    }
    mWebPreIn = mWebPreIn.load() + eIn;
    mWebPreOut = mWebPreOut.load() + eOut;
  }
  mDKPrePtr[0] = mDKPre.data();
  sample** ampInput = mDKPrePtr;

  // The amp: the channel's capture if one is loaded, otherwise our built-in amp for that channel
  const int channel = std::clamp((int)std::lround(GetParam(kDKFirst + dk::pAmpSlot)->Value()), 0, 2);
  double ampKnobs[7];
  for (int k = 0; k < 7; k++)
    ampKnobs[k] = GetParam(kDKFirst + dk::pAmpKnobs + channel * 7 + k)->Value();
  if (mModel != nullptr)
  {
    // GAIN drives the capture harder or softer (-18..+12 dB); the rest is EQ after it
    const double drive = DBToAmp(-18.0 + 30.0 * ampKnobs[0]);
    for (size_t s = 0; s < numFrames; s++)
      mDKPre[s] *= drive;
    mModel->process(ampInput, mOutputPointers, nFrames);
    mCaptureTone.SetKnobs(ampKnobs);
    for (size_t s = 0; s < numFrames; s++)
      mOutputPointers[0][s] = mCaptureTone.Process(mOutputPointers[0][s]);
    mAmpPlaying = -1;
  }
  else
  {
    if (channel != mAmpPlaying)
    {
      mAmps[channel].Clear();
      mAmpPlaying = channel;
    }
    mAmps[channel].SetKnobs(ampKnobs);
    mAmps[channel].Process(mDKPre.data(), mOutputPointers[0], numFrames);
    for (size_t c = 1; c < numChannelsInternal; c++)
      std::copy(mOutputPointers[0], mOutputPointers[0] + numFrames, mOutputPointers[c]);
  }
  // Apply the noise gate after the NAM
  sample** gateGainOutput =
    noiseGateActive ? mNoiseGateGain.Process(mOutputPointers, numChannelsInternal, numFrames) : mOutputPointers;


  sample** toneStackOutPointers = (toneStackActive && mToneStack != nullptr)
                                    ? mToneStack->Process(gateGainOutput, numChannelsInternal, nFrames)
                                    : gateGainOutput;

  // The cab: one of the built-in cabinets with its movable mic, or the loaded IR file
  sample** irPointers = toneStackOutPointers;
  const bool cabOn = GetParam(kIRToggle)->Value();
  const int cabType = std::clamp((int)std::lround(GetParam(kDKFirst + dk::pCabType)->Value()), 0, 5);
  const bool useIR = cabOn && cabType == 5 && mIR != nullptr;
  const bool irOn = cabOn; // for the cab MIX knob
  if (useIR)
    irPointers = mIR->Process(toneStackOutPointers, numChannelsInternal, numFrames);
  else if (cabOn)
  {
    mCab.Set(cabType == 5 ? 0 : cabType, GetParam(kDKFirst + dk::pMicX)->Value(), GetParam(kDKFirst + dk::pMicY)->Value(),
             GetParam(kDKFirst + dk::pMicDist)->Value(), (int)std::lround(GetParam(kDKFirst + dk::pMicType)->Value()));
    for (size_t s = 0; s < numFrames; s++)
      mDKAmp[s] = mCab.Process(toneStackOutPointers[0][s]);
    mDKPrePtr[0] = mDKAmp.data();
    irPointers = mDKPrePtr;
  }
  // Cab mix (cab vs. straight amp) and cab level
  mDK.ProcessCab(toneStackOutPointers[0], irPointers[0], mDKCab.data(), numFrames, irOn);
  sample* cabPtr[1] = {mDKCab.data()};

  // Wraith chopper: after the amp and cab, so the cuts stay sharp, and before the delay and
  // reverb, so their tails ring on through the gaps
  _ProcessChopper(cabPtr, numChannelsInternal, numFrames);

  // And the HPF for DC offset (Issue 271)
  const double highPassCutoffFreq = kDCBlockerFrequency;
  const recursive_linear_filter::HighPassParams highPassParams(sampleRate, highPassCutoffFreq);
  mHighPass.SetParams(highPassParams);
  sample** hpfPointers = mHighPass.Process(cabPtr, numChannelsInternal, numFrames);

  // EQ, presence, doubler, room, stereo chorus, delay, reverb and FX volume -> stereo
  mDK.ProcessPost(hpfPointers[0], mDKL.data(), mDKR.data(), numFrames);

  // restore previous floating point state
  std::feupdateenv(&fe_state);

  // Tuner: keep the last moments of the input (before any effects) for pitch detection
  if (mTunerOn)
  {
    size_t w = mTunerWrite.load();
    for (size_t s = 0; s < numFrames; s++)
    {
      const float v = (float)mInputPointers[0][s];
      if (mTunerOdd)
      {
        mTunerRing[w & (kTunerRingSize - 1)] = 0.5f * (mTunerHalf + v);
        w++;
      }
      else
        mTunerHalf = v;
      mTunerOdd = !mTunerOdd;
    }
    mTunerWrite.store(w);
  }
  const bool tunerMuted = mTunerOn && mTunerMute;

  // Out to the host: left and right (a mono output gets both mixed)
  {
    const double gain = tunerMuted ? 0.0 : mOutputGain;
    for (size_t c = 0; c < numChannelsExternalOut; c++)
    {
      for (size_t s = 0; s < numFrames; s++)
      {
        double v = numChannelsExternalOut == 1 ? 0.5 * (mDKL[s] + mDKR[s]) : (c % 2 == 0 ? mDKL[s] : mDKR[s]);
        v *= gain;
#ifdef APP_API // Ensure valid output to interface
        v = std::clamp(v, -1.0, 1.0);
#endif
        outputs[c][s] = (sample)v;
      }
    }
  }
  _UpdateMeters(mInputPointers, outputs, numFrames, numChannelsInternal, numChannelsExternalOut);
}

void NeuralAmpModeler::OnReset()
{
  const auto sampleRate = GetSampleRate();
  const int maxBlockSize = GetBlockSize();

  // Tail is because the HPF DC blocker has a decay.
  // 10 cycles should be enough to pass the VST3 tests checking tail behavior.
  // I'm ignoring the model & IR, but it's not the end of the world.
  const int tailCycles = 10;
  // The delay and reverb ring on for a few seconds after the input stops.
  SetTailSize(std::max(tailCycles * (int)(sampleRate / kDCBlockerFrequency), (int)(6.0 * sampleRate)));
  mDK.Reset(sampleRate);
  mAmps[0].Init(sampleRate, dk::kVigil);
  mAmps[1].Init(sampleRate, dk::kGravelord);
  mAmps[2].Init(sampleRate, dk::kRevenant);
  mCaptureTone.Init(sampleRate);
  mCab.Init(sampleRate);
  mAmpPlaying = -1;
  mDKPre.assign((size_t)std::max(maxBlockSize, 1), 0.0);
  mDKCab.assign(mDKPre.size(), 0.0);
  mDKL.assign(mDKPre.size(), 0.0);
  mDKR.assign(mDKPre.size(), 0.0);
  mDKAmp.assign(mDKPre.size(), 0.0);
  mInputSender.Reset(sampleRate);
  mOutputSender.Reset(sampleRate);
  // If there is a model or IR loaded, they need to be checked for resampling.
  _ResetModelAndIR(sampleRate, GetBlockSize());
  mToneStack->Reset(sampleRate, maxBlockSize);
  _UpdateLatency();
}

void NeuralAmpModeler::OnIdle()
{
#if defined(APP_API) && defined(OS_WIN)
  // Standalone app: give the window (title bar + taskbar) the skull bell icon
  static bool sIconSet = false;
  if (!sIconSet && gHWND)
  {
    HICON hBig = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(IDI_ICON1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    HICON hSmall = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(IDI_ICON1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    if (hBig)
      SendMessageW(gHWND, WM_SETICON, ICON_BIG, (LPARAM)hBig);
    if (hSmall)
      SendMessageW(gHWND, WM_SETICON, ICON_SMALL, (LPARAM)hSmall);
    sIconSet = true;
  }
#endif
  mInputSender.TransmitData(*this);
  mOutputSender.TransmitData(*this);
  _MidiApply();
  _UpdateAmpSlot();

  if (mWebView && mWebReady)
  {
    if (mWebFilesDirty.exchange(false))
    {
      _RefreshFileLists(mWebForceRescan);
      mWebForceRescan = false;
      _SendFilesToWeb();
    }
    _RunTuner();
    _SendAudioInfoToWeb(false);
    const float inPeak = mWebInPeak.exchange(0.0f);
    const float outPeak = mWebOutPeak.exchange(0.0f);
    const float gateGR = mWebGateGR.exchange(0.0f);
    std::stringstream ss;
    // What the engine itself has switched on, and how much the pedals before the amp change the level
    const double preIn = mWebPreIn.exchange(0.0), preOut = mWebPreOut.exchange(0.0);
    const double preDb = (preIn > 1e-9 && preOut > 1e-12) ? 10.0 * std::log10(preOut / preIn) : 0.0;
    std::string onList;
    for (int i = 0; i < dk::kNumDKParams; i++)
    {
      if (dk::kDKParams[i].type == dk::kSwitch && dk::kDKParams[i].scope == dk::kOn && i != dk::pGateHard && GetParam(kDKFirst + i)->Value() > 0.5)
        onList += std::string(onList.empty() ? "" : ",") + dk::kDKParams[i].key;
    }
    ss << "{\"type\":\"meters\",\"in\":" << inPeak << ",\"out\":" << outPeak << ",\"gate\":" << gateGR
       << ",\"preDb\":" << preDb << ",\"preLive\":" << (preIn > 1e-9 ? 1 : 0) << ",\"engineOn\":\"" << onList << "\"}";
    _SendToWeb(ss.str());
  }

  if (mNewModelLoadedInDSP)
  {
    if (auto* pGraphics = GetUI())
    {
      _UpdateControlsFromModel();
      mNewModelLoadedInDSP = false;
    }
  }
  if (mModelCleared)
  {
    if (auto* pGraphics = GetUI())
    {
      // FIXME -- need to disable only the "normalized" model
      // pGraphics->GetControlWithTag(kCtrlTagOutputMode)->SetDisabled(false);
      static_cast<NAMSettingsPageControl*>(pGraphics->GetControlWithTag(kCtrlTagSettingsBox))->ClearModelInfo();
      if (auto* p = pGraphics->GetControlWithTag(kCtrlTagSlimmableIcon))
        p->Hide(true);
      if (auto* p = pGraphics->GetControlWithTag(kCtrlTagSlimOverlayBackdrop))
        p->Hide(true);
      if (auto* p = pGraphics->GetControlWithTag(kCtrlTagSlimKnob))
        p->Hide(true);
      pGraphics->SetAllControlsDirty();
      mModelCleared = false;
    }
  }
}

// Deathknell Requiem projects: the three amp channels' captures, the IR and every parameter
// (pedals and FX included). Projects from the original plugin still load through the code below.
static const char* kDKStateHeader = "###DeathknellRequiem###";

bool NeuralAmpModeler::SerializeState(IByteChunk& chunk) const
{
  WDL_String header(kDKStateHeader);
  chunk.PutStr(header.Get());
  const int stateVersion = 1;
  chunk.Put(&stateVersion);
  for (int i = 0; i < 3; i++)
    chunk.PutStr(mSlotPaths[i].Get());
  chunk.PutStr(mIRPath.Get());
  return SerializeParams(chunk);
}

bool NeuralAmpModeler::_SerializeStateLegacy(IByteChunk& chunk) const
{
  // If this isn't here when unserializing, then we know we're dealing with something before v0.8.0.
  WDL_String header("###NeuralAmpModeler###"); // Don't change this!
  chunk.PutStr(header.Get());
  // Plugin version, so we can load legacy serialized states in the future!
  WDL_String version(PLUG_VERSION_STR);
  chunk.PutStr(version.Get());
  // Model directory (don't serialize the model itself; we'll just load it again
  // when we unserialize)
  chunk.PutStr(mNAMPath.Get());
  chunk.PutStr(mIRPath.Get());
  return SerializeParams(chunk);
}

int NeuralAmpModeler::UnserializeState(const IByteChunk& chunk, int startPos)
{
  // Look for the expected header. If it's there, then we'll know what to do.
  WDL_String header;
  int pos = startPos;
  pos = chunk.GetStr(header, pos);

  if (strcmp(header.Get(), kDKStateHeader) == 0)
  {
    int stateVersion = 0;
    pos = chunk.Get(&stateVersion, pos);
    WDL_String paths[3], ir;
    for (int i = 0; i < 3; i++)
      pos = chunk.GetStr(paths[i], pos);
    pos = chunk.GetStr(ir, pos);
    pos = UnserializeParams(chunk, pos);
    OnParamReset(kPresetRecall);
    for (int i = 0; i < 3; i++)
      mSlotPaths[i].Set(paths[i].Get());
    mActiveSlot = std::clamp((int)std::lround(GetParam(kDKFirst + dk::pAmpSlot)->Value()), 0, 2);
    mIRPath.Set(ir.Get());
    if (mSlotPaths[mActiveSlot].GetLength())
      _StageModel(WDL_String(mSlotPaths[mActiveSlot].Get()));
    else
      mShouldRemoveModel = true;
    if (mIRPath.GetLength())
      _StageIR(mIRPath);
    if (mWebView && mWebReady)
      _SendFullStateToWeb();
    return pos;
  }

  const char* kExpectedHeader = "###NeuralAmpModeler###";
  if (strcmp(header.Get(), kExpectedHeader) == 0)
  {
    return _UnserializeStateWithKnownVersion(chunk, pos);
  }
  else
  {
    return _UnserializeStateWithUnknownVersion(chunk, startPos);
  }
}

void NeuralAmpModeler::OnUIOpen()
{
  Plugin::OnUIOpen();

  if (mNAMPath.GetLength())
  {
    SendControlMsgFromDelegate(kCtrlTagModelFileBrowser, kMsgTagLoadedModel, mNAMPath.GetLength(), mNAMPath.Get());
    // If it's not loaded yet, then mark as failed.
    // If it's yet to be loaded, then the completion handler will set us straight once it runs.
    if (mModel == nullptr && mStagedModel == nullptr)
      SendControlMsgFromDelegate(kCtrlTagModelFileBrowser, kMsgTagLoadFailed);
  }

  if (mIRPath.GetLength())
  {
    SendControlMsgFromDelegate(kCtrlTagIRFileBrowser, kMsgTagLoadedIR, mIRPath.GetLength(), mIRPath.Get());
    if (mIR == nullptr && mStagedIR == nullptr)
      SendControlMsgFromDelegate(kCtrlTagIRFileBrowser, kMsgTagLoadFailed);
  }

  if (mModel != nullptr)
  {
    _UpdateControlsFromModel();
  }
}

void NeuralAmpModeler::OnParamChange(int paramIdx)
{
  switch (paramIdx)
  {
    // Changes to the input gain
    case kCalibrateInput:
    case kInputCalibrationLevel:
    case kInputLevel: _SetInputGain(); break;
    // Changes to the output gain
    case kOutputLevel:
    case kOutputMode: _SetOutputGain(); break;
    // Tone stack:
    case kToneBass: mToneStack->SetParam("bass", GetParam(paramIdx)->Value()); break;
    case kToneMid: mToneStack->SetParam("middle", GetParam(paramIdx)->Value()); break;
    case kToneTreble: mToneStack->SetParam("treble", GetParam(paramIdx)->Value()); break;
    case kSlim: _ApplySlimParamToLoadedNAMs(); break;
    default: break;
  }
}

void NeuralAmpModeler::OnUIClose()
{
  mWebView = nullptr;
  mWebReady = false;
  Plugin::OnUIClose();
}

void NeuralAmpModeler::OnParamChangeUI(int paramIdx, EParamSource source)
{
  if (source != kUI && mWebView && mWebReady)
  {
    std::stringstream ss;
    ss << "{\"type\":\"param\",\"idx\":" << paramIdx << ",\"value\":" << GetParam(paramIdx)->GetNormalized() << "}";
    _SendToWeb(ss.str());
  }

  if (auto pGraphics = GetUI())
  {
    bool active = GetParam(paramIdx)->Bool();

    switch (paramIdx)
    {
      case kNoiseGateActive: pGraphics->GetControlWithParamIdx(kNoiseGateThreshold)->SetDisabled(!active); break;
      case kEQActive:
        pGraphics->ForControlInGroup("EQ_KNOBS", [active](IControl* pControl) { pControl->SetDisabled(!active); });
        break;
      case kIRToggle: pGraphics->GetControlWithTag(kCtrlTagIRFileBrowser)->SetDisabled(!active); break;
      default: break;
    }
  }
}

bool NeuralAmpModeler::OnMessage(int msgTag, int ctrlTag, int dataSize, const void* pData)
{
  switch (msgTag)
  {
    case kMsgTagClearModel: mShouldRemoveModel = true; return true;
    case kMsgTagClearIR: mShouldRemoveIR = true; return true;
    case kMsgTagHighlightColor:
    {
      mHighLightColor.Set((const char*)pData);

      if (GetUI())
      {
        GetUI()->ForStandardControlsFunc([&](IControl* pControl) {
          if (auto* pVectorBase = pControl->As<IVectorBase>())
          {
            IColor color = IColor::FromColorCodeStr(mHighLightColor.Get());

            pVectorBase->SetColor(kX1, color);
            pVectorBase->SetColor(kPR, color.WithOpacity(0.3f));
            pVectorBase->SetColor(kFR, color.WithOpacity(0.4f));
            pVectorBase->SetColor(kX3, color.WithContrast(0.1f));
          }
          pControl->GetUI()->SetAllControlsDirty();
        });
      }

      return true;
    }
    default: return false;
  }
}

// Private methods ============================================================

void NeuralAmpModeler::_AllocateIOPointers(const size_t nChans)
{
  if (mInputPointers != nullptr)
    throw std::runtime_error("Tried to re-allocate mInputPointers without freeing");
  mInputPointers = new sample*[nChans];
  if (mInputPointers == nullptr)
    throw std::runtime_error("Failed to allocate pointer to input buffer!\n");
  if (mOutputPointers != nullptr)
    throw std::runtime_error("Tried to re-allocate mOutputPointers without freeing");
  mOutputPointers = new sample*[nChans];
  if (mOutputPointers == nullptr)
    throw std::runtime_error("Failed to allocate pointer to output buffer!\n");
}

void NeuralAmpModeler::_ApplyDSPStaging()
{
  // Remove marked modules
  if (mShouldRemoveModel)
  {
    mModel = nullptr;
    mNAMPath.Set("");
    mSlotPaths[mActiveSlot].Set("");
    mShouldRemoveModel = false;
    mModelCleared = true;
    _UpdateLatency();
    _SetInputGain();
    _SetOutputGain();
  }
  if (mShouldRemoveIR)
  {
    mIR = nullptr;
    mIRPath.Set("");
    mShouldRemoveIR = false;
  }
  // Move things from staged to live
  if (mStagedModel != nullptr)
  {
    mModel = std::move(mStagedModel);
    mStagedModel = nullptr;
    mNewModelLoadedInDSP = true;
    _UpdateLatency();
    _SetInputGain();
    _SetOutputGain();
  }
  if (mStagedIR != nullptr)
  {
    mIR = std::move(mStagedIR);
    mStagedIR = nullptr;
  }
}

void NeuralAmpModeler::_DeallocateIOPointers()
{
  if (mInputPointers != nullptr)
  {
    delete[] mInputPointers;
    mInputPointers = nullptr;
  }
  if (mInputPointers != nullptr)
    throw std::runtime_error("Failed to deallocate pointer to input buffer!\n");
  if (mOutputPointers != nullptr)
  {
    delete[] mOutputPointers;
    mOutputPointers = nullptr;
  }
  if (mOutputPointers != nullptr)
    throw std::runtime_error("Failed to deallocate pointer to output buffer!\n");
}

void NeuralAmpModeler::_FallbackDSP(iplug::sample** inputs, iplug::sample** outputs, const size_t numChannels,
                                    const size_t numFrames)
{
  for (auto c = 0; c < numChannels; c++)
    for (auto s = 0; s < numFrames; s++)
      mOutputArray[c][s] = mInputArray[c][s];
}

void NeuralAmpModeler::_ResetModelAndIR(const double sampleRate, const int maxBlockSize)
{
  // Model
  if (mStagedModel != nullptr)
  {
    mStagedModel->Reset(sampleRate, maxBlockSize);
  }
  else if (mModel != nullptr)
  {
    mModel->Reset(sampleRate, maxBlockSize);
  }

  // IR
  if (mStagedIR != nullptr)
  {
    const double irSampleRate = mStagedIR->GetSampleRate();
    if (irSampleRate != sampleRate)
    {
      const auto irData = mStagedIR->GetData();
      mStagedIR = std::make_unique<dsp::ImpulseResponse>(irData, sampleRate);
    }
  }
  else if (mIR != nullptr)
  {
    const double irSampleRate = mIR->GetSampleRate();
    if (irSampleRate != sampleRate)
    {
      const auto irData = mIR->GetData();
      mStagedIR = std::make_unique<dsp::ImpulseResponse>(irData, sampleRate);
    }
  }
}

void NeuralAmpModeler::_SetInputGain()
{
  // The Amp tab's GAIN and MASTER knobs replace NAM's own input and output knobs
  iplug::sample inputGainDB = 0.0;
  // Input calibration
  if ((mModel != nullptr) && (mModel->HasInputLevel()) && GetParam(kCalibrateInput)->Bool())
  {
    inputGainDB += GetParam(kInputCalibrationLevel)->Value() - mModel->GetInputLevel();
  }
  mInputGain = DBToAmp(inputGainDB);
}

void NeuralAmpModeler::_SetOutputGain()
{
  double gainDB = 0.0;
  if (mModel != nullptr)
  {
    const int outputMode = GetParam(kOutputMode)->Int();
    switch (outputMode)
    {
      case 1: // Normalized
        if (mModel->HasLoudness())
        {
          const double loudness = mModel->GetLoudness();
          const double targetLoudness = -18.0;
          gainDB += (targetLoudness - loudness);
        }
        break;
      case 2: // Calibrated
        if (mModel->HasOutputLevel())
        {
          const double inputLevel = GetParam(kInputCalibrationLevel)->Value();
          const double outputLevel = mModel->GetOutputLevel();
          gainDB += (outputLevel - inputLevel);
        }
        break;
      case 0: // Raw
      default: break;
    }
  }
  mOutputGain = DBToAmp(gainDB);
}

void NeuralAmpModeler::_ApplySlimParamToLoadedNAMs()
{
  const double v = GetParam(kSlim)->Value();
  auto apply = [v](ResamplingNAM* p) {
    if (p == nullptr)
      return;
    if (nam::SlimmableModel* s = p->GetSlimmableModel())
      s->SetSlimmableSize(v);
  };
  apply(mModel.get());
  apply(mStagedModel.get());
}

std::string NeuralAmpModeler::_StageModel(const WDL_String& modelPath)
{
  WDL_String previousNAMPath = mNAMPath;
  try
  {
    auto dspPath = std::filesystem::u8path(modelPath.Get());
    std::unique_ptr<nam::DSP> model = nam::get_dsp(dspPath);

    // Check that the model has 1 input and 1 output channel
    if (model->NumInputChannels() != 1)
    {
      throw std::runtime_error("Model must have 1 input channel, but has " + std::to_string(model->NumInputChannels()));
    }
    if (model->NumOutputChannels() != 1)
    {
      throw std::runtime_error("Model must have 1 output channel, but has "
                               + std::to_string(model->NumOutputChannels()));
    }

    std::unique_ptr<ResamplingNAM> temp = std::make_unique<ResamplingNAM>(std::move(model), GetSampleRate());
    temp->Reset(GetSampleRate(), GetBlockSize());
    if (nam::SlimmableModel* slimmable = temp->GetSlimmableModel())
    {
      slimmable->SetSlimmableSize(GetParam(kSlim)->Value());
    }
    mStagedModel = std::move(temp);
    mNAMPath = modelPath;
    mSlotPaths[mActiveSlot] = modelPath; // this amp channel's capture
    SendControlMsgFromDelegate(kCtrlTagModelFileBrowser, kMsgTagLoadedModel, mNAMPath.GetLength(), mNAMPath.Get());
    mWebFilesDirty = true;
  }
  catch (std::runtime_error& e)
  {
    SendControlMsgFromDelegate(kCtrlTagModelFileBrowser, kMsgTagLoadFailed);

    if (mStagedModel != nullptr)
    {
      mStagedModel = nullptr;
    }
    mNAMPath = previousNAMPath;
    std::cerr << "Failed to read DSP module" << std::endl;
    std::cerr << e.what() << std::endl;
    return e.what();
  }
  return "";
}

dsp::wav::LoadReturnCode NeuralAmpModeler::_StageIR(const WDL_String& irPath)
{
  // FIXME it'd be better for the path to be "staged" as well. Just in case the
  // path and the model got caught on opposite sides of the fence...
  WDL_String previousIRPath = mIRPath;
  const double sampleRate = GetSampleRate();
  dsp::wav::LoadReturnCode wavState = dsp::wav::LoadReturnCode::ERROR_OTHER;
  try
  {
    mStagedIR = std::make_unique<dsp::ImpulseResponse>(irPath.Get(), sampleRate);
    wavState = mStagedIR->GetWavState();
  }
  catch (std::runtime_error& e)
  {
    wavState = dsp::wav::LoadReturnCode::ERROR_OTHER;
    std::cerr << "Caught unhandled exception while attempting to load IR:" << std::endl;
    std::cerr << e.what() << std::endl;
  }

  if (wavState == dsp::wav::LoadReturnCode::SUCCESS)
  {
    mIRPath = irPath;
    SendControlMsgFromDelegate(kCtrlTagIRFileBrowser, kMsgTagLoadedIR, mIRPath.GetLength(), mIRPath.Get());
    mWebFilesDirty = true;
  }
  else
  {
    if (mStagedIR != nullptr)
    {
      mStagedIR = nullptr;
    }
    mIRPath = previousIRPath;
    SendControlMsgFromDelegate(kCtrlTagIRFileBrowser, kMsgTagLoadFailed);
  }

  return wavState;
}

size_t NeuralAmpModeler::_GetBufferNumChannels() const
{
  // Assumes input=output (no mono->stereo effects)
  return mInputArray.size();
}

size_t NeuralAmpModeler::_GetBufferNumFrames() const
{
  if (_GetBufferNumChannels() == 0)
    return 0;
  return mInputArray[0].size();
}

void NeuralAmpModeler::_InitToneStack()
{
  // If you want to customize the tone stack, then put it here!
  mToneStack = std::make_unique<dsp::tone_stack::BasicNamToneStack>();
}
void NeuralAmpModeler::_PrepareBuffers(const size_t numChannels, const size_t numFrames)
{
  const bool updateChannels = numChannels != _GetBufferNumChannels();
  const bool updateFrames = updateChannels || (_GetBufferNumFrames() != numFrames);
  //  if (!updateChannels && !updateFrames)  // Could we do this?
  //    return;

  if (updateChannels)
  {
    _PrepareIOPointers(numChannels);
    mInputArray.resize(numChannels);
    mOutputArray.resize(numChannels);
  }
  if (updateFrames)
  {
    for (auto c = 0; c < mInputArray.size(); c++)
    {
      mInputArray[c].resize(numFrames);
      std::fill(mInputArray[c].begin(), mInputArray[c].end(), 0.0);
    }
    for (auto c = 0; c < mOutputArray.size(); c++)
    {
      mOutputArray[c].resize(numFrames);
      std::fill(mOutputArray[c].begin(), mOutputArray[c].end(), 0.0);
    }
  }
  // Would these ever get changed by something?
  for (auto c = 0; c < mInputArray.size(); c++)
    mInputPointers[c] = mInputArray[c].data();
  for (auto c = 0; c < mOutputArray.size(); c++)
    mOutputPointers[c] = mOutputArray[c].data();
}

void NeuralAmpModeler::_PrepareIOPointers(const size_t numChannels)
{
  _DeallocateIOPointers();
  _AllocateIOPointers(numChannels);
}

void NeuralAmpModeler::_ProcessInput(iplug::sample** inputs, const size_t nFrames, const size_t nChansIn,
                                     const size_t nChansOut)
{
  // We'll assume that the main processing is mono for now. We'll handle dual amps later.
  if (nChansOut != 1)
  {
    std::stringstream ss;
    ss << "Expected mono output, but " << nChansOut << " output channels are requested!";
    throw std::runtime_error(ss.str());
  }

  // On the standalone, we can probably assume that the user has plugged into only one input and they expect it to be
  // carried straight through. Don't apply any division over nChansIn because we're just "catching anything out there."
  // However, in a DAW, it's probably something providing stereo, and we want to take the average in order to avoid
  // doubling the loudness. (This would change w/ double mono processing)
  double gain = mInputGain;
#ifndef APP_API
  gain /= (float)nChansIn;
#endif
  // Assume _PrepareBuffers() was already called
  for (size_t c = 0; c < nChansIn; c++)
    for (size_t s = 0; s < nFrames; s++)
      if (c == 0)
        mInputArray[0][s] = gain * inputs[c][s];
      else
        mInputArray[0][s] += gain * inputs[c][s];
}

void NeuralAmpModeler::_ProcessOutput(iplug::sample** inputs, iplug::sample** outputs, const size_t nFrames,
                                      const size_t nChansIn, const size_t nChansOut)
{
  const double gain = mOutputGain;
  // Assume _PrepareBuffers() was already called
  if (nChansIn != 1)
    throw std::runtime_error("Plugin is supposed to process in mono.");
  // Broadcast the internal mono stream to all output channels.
  const size_t cin = 0;
  for (auto cout = 0; cout < nChansOut; cout++)
    for (auto s = 0; s < nFrames; s++)
#ifdef APP_API // Ensure valid output to interface
      outputs[cout][s] = std::clamp(gain * inputs[cin][s], -1.0, 1.0);
#else // In a DAW, other things may come next and should be able to handle large
      // values.
      outputs[cout][s] = gain * inputs[cin][s];
#endif
}

void NeuralAmpModeler::_UpdateControlsFromModel()
{
  if (mModel == nullptr)
  {
    return;
  }
  if (auto* pGraphics = GetUI())
  {
    ModelInfo modelInfo;
    modelInfo.sampleRate.known = true;
    modelInfo.sampleRate.value = mModel->GetEncapsulatedSampleRate();
    modelInfo.inputCalibrationLevel.known = mModel->HasInputLevel();
    modelInfo.inputCalibrationLevel.value = mModel->HasInputLevel() ? mModel->GetInputLevel() : 0.0;
    modelInfo.outputCalibrationLevel.known = mModel->HasOutputLevel();
    modelInfo.outputCalibrationLevel.value = mModel->HasOutputLevel() ? mModel->GetOutputLevel() : 0.0;

    static_cast<NAMSettingsPageControl*>(pGraphics->GetControlWithTag(kCtrlTagSettingsBox))->SetModelInfo(modelInfo);

    const bool disableInputCalibrationControls = !mModel->HasInputLevel();
    pGraphics->GetControlWithTag(kCtrlTagCalibrateInput)->SetDisabled(disableInputCalibrationControls);
    pGraphics->GetControlWithTag(kCtrlTagInputCalibrationLevel)->SetDisabled(disableInputCalibrationControls);
    {
      auto* c = static_cast<OutputModeControl*>(pGraphics->GetControlWithTag(kCtrlTagOutputMode));
      c->SetNormalizedDisable(!mModel->HasLoudness());
      c->SetCalibratedDisable(!mModel->HasOutputLevel());
    }

    if (auto* pSlimIcon = pGraphics->GetControlWithTag(kCtrlTagSlimmableIcon))
    {
      const bool show = mModel->GetSlimmableModel() != nullptr;
      pSlimIcon->Hide(!show);
    }
  }
}

void NeuralAmpModeler::_UpdateLatency()
{
  int latency = 0;
  if (mModel)
  {
    latency += mModel->GetLatency();
  }
  // Other things that add latency here...

  // Feels weird to have to do this.
  if (GetLatency() != latency)
  {
    SetLatency(latency);
  }
}

void NeuralAmpModeler::_UpdateMeters(sample** inputPointer, sample** outputPointer, const size_t nFrames,
                                     const size_t nChansIn, const size_t nChansOut)
{
  // Right now, we didn't specify MAXNC when we initialized these, so it's 1.
  const int nChansHack = 1;
  mInputSender.ProcessBlock(inputPointer, (int)nFrames, kCtrlTagInputMeter, nChansHack);
  mOutputSender.ProcessBlock(outputPointer, (int)nFrames, kCtrlTagOutputMeter, nChansHack);

  // Peaks for the web GUI meters (read and reset in OnIdle)
  float inPeak = 0.0f, outPeak = 0.0f;
  for (size_t i = 0; i < nFrames; i++)
  {
    inPeak = std::max(inPeak, (float)std::fabs(inputPointer[0][i]));
    outPeak = std::max(outPeak, (float)std::fabs(outputPointer[0][i]));
  }
  if (inPeak > mWebInPeak.load())
    mWebInPeak = inPeak;
  if (outPeak > mWebOutPeak.load())
    mWebOutPeak = outPeak;
}

// Deathknell Requiem: Wraith chopper ===========================================
// Cuts the sound on and off in time with the song: on for the first half of each
// step, off for the second half. The step length is a note value (1/16 etc.) at
// the host tempo. While the host is playing, the chops line up with its beat grid.

void NeuralAmpModeler::_ProcessChopper(iplug::sample** buffers, size_t numChannels, size_t numFrames)
{
  const bool active = GetParam(kChopActive)->Bool();
  if (!active && !mChopWasActive && mChopGain >= 1.0)
    return; // bypassed and fully open: nothing to do

  static const double kBeatsPerStep[] = {2.0, 1.0, 1.5, 0.5, 1.0 / 3.0, 0.25, 0.125};
  const int rateIdx = std::clamp(GetParam(kChopRate)->Int(), 0, 6);
  const double beats = kBeatsPerStep[rateIdx];
  double tempo = GetTempo();
  if (!(tempo > 1.0))
    tempo = 120.0;
  const double sampleRate = GetSampleRate();
  const double stepsPerSample = tempo / (60.0 * beats * sampleRate);
  const double smooth = 1.0 - std::exp(-1.0 / (0.0015 * sampleRate)); // ~1.5 ms ramps

  if (active && GetTransportIsRunning())
    mChopPhase = std::fmod(std::max(0.0, GetPPQPos()) / beats, 1.0); // lock to the host's grid
  else if (active && !mChopWasActive)
    mChopPhase = 0.0; // start each press with the sound on
  mChopWasActive = active;

  for (size_t s = 0; s < numFrames; s++)
  {
    const double target = (!active || mChopPhase < 0.5) ? 1.0 : 0.0;
    mChopGain += (target - mChopGain) * smooth;
    if (!active && mChopGain > 0.9999)
      mChopGain = 1.0;
    for (size_t c = 0; c < numChannels; c++)
      buffers[c][s] *= (sample)mChopGain;
    mChopPhase += stepsPerSample;
    if (mChopPhase >= 1.0)
      mChopPhase -= std::floor(mChopPhase);
  }
}

// Deathknell Requiem web GUI ================================================

void NeuralAmpModeler::_LoadWebUI(IWebViewControl* pWebView)
{
#ifdef OS_WIN
  // WebView2 can't take a page this big as a string, so serve it from a file in the temp folder.
  wchar_t tempDir[MAX_PATH] = {0};
  GetTempPathW(MAX_PATH, tempDir);
  std::wstring pathW = std::wstring(tempDir) + L"DeathknellRequiemUI.html";
  {
    std::ofstream f(pathW, std::ios::binary | std::ios::trunc);
    f << DKRequiemUIHTML();
  }
  WDL_String path;
  UTF16ToUTF8(path, pathW.c_str());
  std::string url(path.Get());
  std::replace(url.begin(), url.end(), '\\', '/');
  url = "/" + url; // LoadFile() adds "file://"
  pWebView->LoadFile(url.c_str());
#else
  pWebView->LoadHTML(DKRequiemUIHTML().c_str());
#endif
}

void NeuralAmpModeler::_SendToWeb(const std::string& json)
{
  if (!mWebView)
    return;
  const std::string script = "window.DK && DK.recv(" + json + ");";
  mWebView->EvaluateJavaScript(script.c_str());
}

void NeuralAmpModeler::_SendFilesToWeb()
{
  nlohmann::json j;
  j["type"] = "files";
  j["model"] = std::string(mNAMPath.Get());
  j["ir"] = std::string(mIRPath.Get());
  int modelIdx = -1, irIdx = -1;
  for (size_t i = 0; i < mModelList.size(); i++)
    if (mModelList[i].path == mNAMPath.Get())
      modelIdx = (int)i;
  for (size_t i = 0; i < mIRList.size(); i++)
    if (mIRList[i].path == mIRPath.Get())
      irIdx = (int)i;
  j["modelIdx"] = modelIdx;
  j["irIdx"] = irIdx;
  nlohmann::json slots = nlohmann::json::array();
  for (int i = 0; i < 3; i++)
    slots.push_back(std::string(mSlotPaths[i].Get()));
  j["slots"] = slots;
  _SendToWeb(j.dump());
}

namespace
{
std::string _DKLower(std::string s)
{
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
  return s;
}

// Read the capture's tone type from the .nam file's metadata (it sits near the start of the file).
// Falls back to guessing from the file name.
// std::filesystem's directory listing needs macOS 10.15, and the project targets older macOS, so use WDL.
std::string _DKReadHead(const std::string& utf8Path, size_t bytes)
{
  std::string head(bytes, '\0');
#ifdef OS_WIN
  wchar_t wpath[4096];
  UTF8ToUTF16(wpath, utf8Path.c_str(), 4096);
  FILE* f = _wfopen(wpath, L"rb");
#else
  FILE* f = fopen(utf8Path.c_str(), "rb");
#endif
  if (!f)
    return "";
  head.resize(fread(&head[0], 1, bytes, f));
  fclose(f);
  return head;
}

std::string _DKCaptureType(const std::string& file, const std::string& name)
{
  const std::string head = _DKReadHead(file, 32768);
  std::string type;
  const auto key = head.find("\"tone_type\"");
  if (key != std::string::npos)
  {
    const auto colon = head.find(':', key);
    if (colon != std::string::npos)
    {
      const auto q1 = head.find('"', colon);
      const auto nl = head.find_first_of(",}", colon);
      if (q1 != std::string::npos && (nl == std::string::npos || q1 < nl))
      {
        const auto q2 = head.find('"', q1 + 1);
        if (q2 != std::string::npos)
          type = _DKLower(head.substr(q1 + 1, q2 - q1 - 1));
      }
    }
  }
  if (type == "clean" || type == "crunch" || type == "overdrive" || type == "hi_gain" || type == "fuzz")
    return type;
  const std::string n = _DKLower(name);
  if (n.find("fuzz") != std::string::npos)
    return "fuzz";
  if (n.find("clean") != std::string::npos)
    return "clean";
  if (n.find("crunch") != std::string::npos || n.find("edge") != std::string::npos)
    return "crunch";
  if (n.find("hi gain") != std::string::npos || n.find("high gain") != std::string::npos || n.find("hi-gain") != std::string::npos
      || n.find("higain") != std::string::npos || n.find("lead") != std::string::npos || n.find("metal") != std::string::npos
      || n.find("djent") != std::string::npos)
    return "hi_gain";
  if (n.find("drive") != std::string::npos || n.find(" od") != std::string::npos || n.find("dirt") != std::string::npos
      || n.find("rhythm") != std::string::npos)
    return "overdrive";
  return "";
}

int _DKTypeRank(const std::string& t)
{
  if (t == "clean")
    return 0;
  if (t == "crunch")
    return 1;
  if (t == "overdrive")
    return 2;
  if (t == "hi_gain")
    return 3;
  if (t == "fuzz")
    return 4;
  return 5;
}

std::vector<NeuralAmpModeler::DKFile> _DKScanFolder(const std::string& dir, bool isModel)
{
  std::vector<NeuralAmpModeler::DKFile> out;
  WDL_DirScan scan;
  if (!scan.First(dir.c_str()))
  {
    do
    {
      if (scan.GetCurrentIsDirectory())
        continue;
      const std::string fn = scan.GetCurrentFN();
      const auto dot = fn.find_last_of('.');
      if (dot == std::string::npos || dot == 0)
        continue;
      if (_DKLower(fn.substr(dot)) != (isModel ? ".nam" : ".wav"))
        continue;
      WDL_String full;
      scan.GetCurrentFullFN(&full);
      NeuralAmpModeler::DKFile f;
      f.path = full.Get();
      f.name = fn.substr(0, dot);
      if (isModel)
        f.type = _DKCaptureType(f.path, f.name);
      out.push_back(f);
    } while (!scan.Next());
  }
  std::sort(out.begin(), out.end(), [](const NeuralAmpModeler::DKFile& a, const NeuralAmpModeler::DKFile& b) {
    const int ra = _DKTypeRank(a.type), rb = _DKTypeRank(b.type);
    if (ra != rb)
      return ra < rb;
    return _DKLower(a.name) < _DKLower(b.name);
  });
  return out;
}
} // namespace

void NeuralAmpModeler::_RefreshFileLists(bool force)
{
  for (int k = 0; k < 2; k++)
  {
    const bool isModel = k == 0;
    const WDL_String& current = isModel ? mNAMPath : mIRPath;
    auto& list = isModel ? mModelList : mIRList;
    auto& listDir = isModel ? mModelListDir : mIRListDir;
    if (!current.GetLength())
      continue;
    WDL_String dirW(current.Get());
    dirW.remove_filepart();
    const std::string dirStr = dirW.Get();
    if (!force && dirStr == listDir)
      continue;
    list = _DKScanFolder(dirStr, isModel);
    listDir = dirStr;
    _SendFileListToWeb(isModel);
  }
}

void NeuralAmpModeler::_SendFileListToWeb(bool isModel)
{
  // Sent in small batches: Windows' web view only takes short scripts.
  const auto& list = isModel ? mModelList : mIRList;
  const char* msgType = isModel ? "modelList" : "irList";
  nlohmann::json batch = nlohmann::json::array();
  size_t batchChars = 0;
  bool first = true;
  auto flush = [&](bool last) {
    nlohmann::json j;
    j["type"] = msgType;
    j["reset"] = first;
    j["items"] = batch;
    _SendToWeb(j.dump());
    first = false;
    batch = nlohmann::json::array();
    batchChars = 0;
  };
  for (const auto& f : list)
  {
    nlohmann::json item;
    item["n"] = f.name;
    item["t"] = f.type;
    const size_t len = item.dump().size();
    if (batchChars + len > 1500 && batch.size())
      flush(false);
    batch.push_back(item);
    batchChars += len;
  }
  flush(true);
}

void NeuralAmpModeler::_PickFile(bool isModel, int index)
{
  const auto& list = isModel ? mModelList : mIRList;
  if (index < 0 || index >= (int)list.size())
    return;
  const WDL_String path(list[index].path.c_str());
  if (isModel)
  {
    const std::string msg = _StageModel(path);
    if (msg.size())
    {
      std::stringstream ss;
      ss << "Failed to load NAM model. Message:\n\n" << msg;
      _ShowMessageBox(GetUI(), ss.str().c_str(), "Failed to load model!", kMB_OK);
    }
  }
  else
  {
    const dsp::wav::LoadReturnCode retCode = _StageIR(path);
    if (retCode != dsp::wav::LoadReturnCode::SUCCESS)
    {
      std::stringstream message;
      message << "Failed to load IR file " << path.Get() << ":\n" << dsp::wav::GetMsgForLoadReturnCode(retCode);
      _ShowMessageBox(GetUI(), message.str().c_str(), "Failed to load IR!", kMB_OK);
    }
  }
  mWebFilesDirty = true;
}

void NeuralAmpModeler::_StepFile(bool isModel, int delta)
{
  _RefreshFileLists(false);
  const auto& list = isModel ? mModelList : mIRList;
  if (list.empty())
    return;
  const std::string current = isModel ? mNAMPath.Get() : mIRPath.Get();
  int idx = -1;
  for (size_t i = 0; i < list.size(); i++)
    if (list[i].path == current)
      idx = (int)i;
  const int n = (int)list.size();
  idx = idx < 0 ? 0 : ((idx + (delta >= 0 ? 1 : -1)) % n + n) % n;
  _PickFile(isModel, idx);
}

void NeuralAmpModeler::_SendFullStateToWeb()
{
  nlohmann::json j;
  j["type"] = "state";
  j["windowScale"] = mDKWindowScale;
  j["model"] = std::string(mNAMPath.Get());
  j["ir"] = std::string(mIRPath.Get());
  std::vector<double> params;
  for (int i = 0; i < kNumParams; i++)
    params.push_back(std::round(GetParam(i)->GetNormalized() * 10000.0) / 10000.0); // short, to fit the message
  j["params"] = params;
  _SendToWeb(j.dump());
}

void NeuralAmpModeler::_OnWebMessage(const char* jsonStr)
{
  nlohmann::json j;
  try
  {
    j = nlohmann::json::parse(jsonStr);
  }
  catch (...)
  {
    return;
  }
  if (!j.is_object())
    return;
  const std::string type = j.value("type", "");

  if (type == "ready")
  {
    mWebReady = true;
    if (auto* pGraphics = GetUI())
      if (std::fabs(pGraphics->GetDrawScale() - mDKWindowScale) > 0.01f)
        pGraphics->Resize(PLUG_WIDTH, PLUG_HEIGHT, mDKWindowScale);
    _SendFullStateToWeb();
    _SendPresetListToWeb();
    _MidiSendToWeb();
    _SendAudioInfoToWeb(true);
    _RefreshFileLists(false);
    _SendFileListToWeb(true);
    _SendFileListToWeb(false);
    _SendFilesToWeb();
  }
  else if (type == "param")
  {
    const int idx = j.value("idx", -1);
    const double value = std::clamp(j.value("value", 0.0), 0.0, 1.0);
    if (idx >= 0 && idx < kNumParams)
    {
      BeginInformHostOfParamChangeFromUI(idx);
      SendParameterValueFromUI(idx, value);
      EndInformHostOfParamChangeFromUI(idx);
    }
  }
  else if (type == "audioSettings")
  {
#if defined(APP_API) && defined(OS_WIN)
    // Opens the standalone app's own audio settings window (driver, interface, channels, buffer)
    if (gHWND)
      PostMessage(gHWND, WM_COMMAND, ID_PREFERENCES, 0);
#endif
  }
  else if (type == "midiLearn")
  {
    const int idx = j.value("idx", -1);
    mMidiLearnMode = j.value("hold", false) ? 1 : 0;
    mMidiLearn = (idx >= 0 && idx < kNumParams && _MidiKindOf(idx) != kMidiNotMappable) ? idx : kMidiOff;
    _MidiSendToWeb();
  }
  else if (type == "midiRemove" || type == "midiMode")
  {
    const int cc = j.value("cc", -1);
    if (cc >= 0 && cc < 128)
    {
      if (type == "midiRemove")
        mMidiParam[cc] = kMidiOff;
      else
        mMidiMode[cc] = j.value("hold", false) ? 1 : 0;
      _MidiSave();
    }
    _MidiSendToWeb();
  }
  else if (type == "midiClear")
  {
    for (int cc = 0; cc < 128; cc++)
      mMidiParam[cc] = kMidiOff;
    _MidiSave();
    _MidiSendToWeb();
  }
  else if (type == "midiSettings")
  {
    if (j.contains("channel"))
      mMidiChannel = std::clamp(j.value("channel", 0), 0, 16);
    if (j.contains("pc"))
      mMidiProgramChange = j.value("pc", true);
    if (j.contains("device"))
      _MidiOpenDevice(j.value("device", std::string("Off")));
    _MidiSave();
    _MidiSendToWeb();
  }
  else if (type == "midiRefresh")
  {
    _MidiSendToWeb();
  }
  else if (type == "tuner")
  {
    mTunerOn = j.value("on", false);
    mTunerMute = j.value("mute", true);
  }
  else if (type == "savePreset")
  {
    _SavePreset(j.value("name", std::string()));
  }
  else if (type == "loadPreset")
  {
    _LoadPreset(j.value("name", std::string()));
  }
  else if (type == "clearModel")
  {
    // back to the built-in amp on this channel
    mSlotPaths[mActiveSlot].Set("");
    mShouldRemoveModel = true;
    mWebFilesDirty = true;
  }
  else if (type == "importPreset")
  {
    _ImportPreset();
  }
  else if (type == "windowSize")
  {
    const float scale = (float)std::clamp(j.value("scale", 1.0), 0.5, 2.0);
    mDKWindowScale = scale;
    if (auto* pGraphics = GetUI())
      pGraphics->Resize(PLUG_WIDTH, PLUG_HEIGHT, scale);
  }
  else if (type == "stepModel" || type == "stepIR")
  {
    _StepFile(type == "stepModel", j.value("dir", 1));
  }
  else if (type == "pickModel" || type == "pickIR")
  {
    _PickFile(type == "pickModel", j.value("index", -1));
  }
  else if (type == "loadModel" || type == "loadIR")
  {
    IGraphics* pGraphics = GetUI();
    if (!pGraphics)
      return;
    const bool isModel = type == "loadModel";
    WDL_String fileName, path;
    if (isModel && mNAMPath.GetLength())
      path.Set(mNAMPath.Get()), path.remove_filepart();
    if (!isModel && mIRPath.GetLength())
      path.Set(mIRPath.Get()), path.remove_filepart();
    pGraphics->PromptForFile(
      fileName, path, EFileAction::Open, isModel ? "nam" : "wav",
      [this, isModel](const WDL_String& chosen, const WDL_String& dir) {
        if (!chosen.GetLength())
          return;
        if (isModel)
        {
          const std::string msg = _StageModel(chosen);
          if (msg.size())
          {
            std::stringstream ss;
            ss << "Failed to load NAM model. Message:\n\n" << msg;
            _ShowMessageBox(GetUI(), ss.str().c_str(), "Failed to load model!", kMB_OK);
          }
        }
        else
        {
          const dsp::wav::LoadReturnCode retCode = _StageIR(chosen);
          if (retCode != dsp::wav::LoadReturnCode::SUCCESS)
          {
            std::stringstream message;
            message << "Failed to load IR file " << chosen.Get() << ":\n";
            message << dsp::wav::GetMsgForLoadReturnCode(retCode);
            _ShowMessageBox(GetUI(), message.str().c_str(), "Failed to load IR!", kMB_OK);
          }
        }
        mWebForceRescan = true;
        mWebFilesDirty = true;
      });
  }
}

// HACK
#include "Unserialization.cpp"

// Tuner ======================================================================

void NeuralAmpModeler::_RunTuner()
{
  if (!mTunerOn)
    return;
  const auto now = std::chrono::steady_clock::now();
  if (now - mTunerLast < std::chrono::milliseconds(60))
    return;
  mTunerLast = now;
  const int n = 2048;
  std::vector<float> buf(n);
  const size_t w = mTunerWrite.load();
  for (int i = 0; i < n; i++)
    buf[i] = mTunerRing[(w - n + i) & (kTunerRingSize - 1)];
  const double hz = dk::DetectPitch(buf.data(), n, GetSampleRate() * 0.5);
  std::stringstream ss;
  ss << "{\"type\":\"tuner\",\"hz\":" << hz << "}";
  _SendToWeb(ss.str());
}

// Presets ====================================================================
// User presets are small JSON files in Documents/Deathknell Requiem/Presets, one per preset,
// holding every parameter by name (so they keep working when new parameters are added).

namespace
{
#ifdef OS_WIN
std::wstring _DKWide(const std::string& utf8)
{
  std::vector<wchar_t> w(utf8.size() + 4);
  UTF8ToUTF16(w.data(), utf8.c_str(), (int)w.size());
  return std::wstring(w.data());
}
#endif

void _DKMakeDir(const std::string& path)
{
#ifdef OS_WIN
  CreateDirectoryW(_DKWide(path).c_str(), nullptr);
#else
  mkdir(path.c_str(), 0755);
#endif
}

bool _DKWriteFile(const std::string& path, const std::string& data)
{
#ifdef OS_WIN
  FILE* f = _wfopen(_DKWide(path).c_str(), L"wb");
#else
  FILE* f = fopen(path.c_str(), "wb");
#endif
  if (!f)
    return false;
  const bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
  fclose(f);
  return ok;
}

std::string _DKSafeName(const std::string& name)
{
  std::string out;
  for (unsigned char c : name)
  {
    if (c < 32 || strchr("<>:\"/\\|?*", c))
      continue;
    out += (char)c;
  }
  while (!out.empty() && (out.back() == ' ' || out.back() == '.'))
    out.pop_back();
  if (out.size() > 60)
    out.resize(60);
  return out;
}
} // namespace

std::string NeuralAmpModeler::_PresetFolder(bool create) const
{
  std::string docs;
#ifdef OS_WIN
  wchar_t* profile = _wgetenv(L"USERPROFILE");
  if (profile)
  {
    WDL_String p;
    UTF16ToUTF8(p, profile);
    docs = std::string(p.Get()) + "\\Documents";
  }
  const char sep = '\\';
#else
  const char* home = getenv("HOME");
  if (home)
    docs = std::string(home) + "/Documents";
  const char sep = '/';
#endif
  if (docs.empty())
    return "";
  const std::string app = docs + sep + "Deathknell Requiem";
  const std::string folder = app + sep + "Presets";
  if (create)
  {
    _DKMakeDir(docs);
    _DKMakeDir(app);
    _DKMakeDir(folder);
  }
  return folder;
}

void NeuralAmpModeler::_SendPresetListToWeb()
{
  std::vector<std::string> names;
  const std::string folder = _PresetFolder(false);
  WDL_DirScan scan;
  if (!folder.empty() && !scan.First(folder.c_str()))
  {
    do
    {
      if (scan.GetCurrentIsDirectory())
        continue;
      const std::string fn = scan.GetCurrentFN();
      if (fn.size() > 5 && _DKLower(fn.substr(fn.size() - 5)) == ".json")
        names.push_back(fn.substr(0, fn.size() - 5));
    } while (!scan.Next());
  }
  std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) { return _DKLower(a) < _DKLower(b); });
  // In batches, to stay under the web view's message size limit on Windows
  size_t i = 0;
  bool first = true;
  do
  {
    nlohmann::json j;
    j["type"] = "presetList";
    j["reset"] = first;
    j["items"] = nlohmann::json::array();
    size_t chars = 0;
    while (i < names.size() && chars < 1500)
    {
      j["items"].push_back(names[i]);
      chars += names[i].size() + 4;
      i++;
    }
    _SendToWeb(j.dump());
    first = false;
  } while (i < names.size());
}

void NeuralAmpModeler::_SavePreset(const std::string& rawName)
{
  const std::string name = _DKSafeName(rawName);
  if (name.empty())
    return;
  const std::string folder = _PresetFolder(true);
  if (folder.empty())
    return;
  nlohmann::json j;
  j["name"] = name;
  j["plugin"] = "Deathknell Requiem";
  nlohmann::json params = nlohmann::json::object();
  for (int i = 0; i < kNumParams; i++)
  {
    if (i == kCalibrateInput || i == kInputCalibrationLevel || i == kOutputMode || i == kSlim || i == kChopActive)
      continue; // settings, not part of a sound
    params[GetParam(i)->GetName()] = GetParam(i)->GetNormalized();
  }
  j["params"] = params;
#ifdef OS_WIN
  const std::string path = folder + "\\" + name + ".json";
#else
  const std::string path = folder + "/" + name + ".json";
#endif
  _DKWriteFile(path, j.dump(2));
  _SendPresetListToWeb();
}

void NeuralAmpModeler::_LoadPreset(const std::string& rawName)
{
  const std::string name = _DKSafeName(rawName);
  const std::string folder = _PresetFolder(false);
  if (name.empty() || folder.empty())
    return;
#ifdef OS_WIN
  const std::string path = folder + "\\" + name + ".json";
#else
  const std::string path = folder + "/" + name + ".json";
#endif
  _ApplyPresetFile(path, nullptr);
}

// Reads a preset .json file and applies its knob settings. Returns false if it isn't one of ours.
bool NeuralAmpModeler::_ApplyPresetFile(const std::string& path, nlohmann::json* pOut)
{
  nlohmann::json j;
  try
  {
    j = nlohmann::json::parse(_DKReadHead(path, 1 << 20));
  }
  catch (...)
  {
    return false;
  }
  if (!j.is_object() || !j.contains("params") || !j["params"].is_object())
    return false;
  const auto& params = j["params"];
  for (int i = 0; i < kNumParams; i++)
  {
    const auto it = params.find(GetParam(i)->GetName());
    if (it == params.end() || !it->is_number())
      continue;
    const double v = std::clamp(it->get<double>(), 0.0, 1.0);
    BeginInformHostOfParamChangeFromUI(i);
    SendParameterValueFromUI(i, v);
    EndInformHostOfParamChangeFromUI(i);
  }
  _SendFullStateToWeb();
  if (pOut)
    *pOut = j;
  return true;
}

// "Load..." next to Save: pick any preset file (shared by a friend, a backup, ...).
// It is applied, then copied into the Presets folder so it shows up in the drop-down.
void NeuralAmpModeler::_ImportPreset()
{
  IGraphics* pGraphics = GetUI();
  if (!pGraphics)
    return;
  WDL_String fileName, dir;
  const std::string folder = _PresetFolder(true);
  if (!folder.empty())
    dir.Set(folder.c_str());
  pGraphics->PromptForFile(fileName, dir, EFileAction::Open, "json", [this, folder](const WDL_String& chosen, const WDL_String&) {
    if (!chosen.GetLength())
      return;
    nlohmann::json j;
    if (!_ApplyPresetFile(chosen.Get(), &j))
    {
      _ShowMessageBox(GetUI(), "That file is not a Deathknell Requiem preset.", "Could not load preset", kMB_OK);
      return;
    }
    // Name: the one saved inside the file, else the file name
    std::string name = (j.contains("name") && j["name"].is_string()) ? j["name"].get<std::string>() : std::string();
    if (name.empty())
    {
      WDL_String base(chosen.Get());
      std::string fn = base.get_filepart();
      if (fn.size() > 5 && _DKLower(fn.substr(fn.size() - 5)) == ".json")
        fn = fn.substr(0, fn.size() - 5);
      name = fn;
    }
    name = _DKSafeName(name);
    if (!name.empty() && !folder.empty())
    {
#ifdef OS_WIN
      const std::string dest = folder + "\\" + name + ".json";
#else
      const std::string dest = folder + "/" + name + ".json";
#endif
      j["name"] = name;
      _DKWriteFile(dest, j.dump(2));
    }
    _SendPresetListToWeb();
    nlohmann::json m;
    m["type"] = "presetLoaded";
    m["name"] = name;
    _SendToWeb(m.dump());
  });
}

// MIDI control and audio device info ==========================================================
//
// Settings > MIDI in the GUI: "Learn" a knob or switch, then move a control on the MIDI
// controller, and that CC drives it from then on. Program change messages pick presets.
// The map is saved in Documents/Deathknell Requiem/midi.json, shared by every copy of the plugin.

namespace
{
EMidiKind _MidiKindOf(int idx)
{
  if (idx >= kDKFirst && idx < kNumParams)
  {
    const auto t = dk::kDKParams[idx - kDKFirst].type;
    return t == dk::kSwitch ? kMidiSwitch : t == dk::kChoice3 ? kMidiThreeWay : kMidiKnob; // kChoice6 (cab model) sweeps like a knob
  }
  switch (idx)
  {
    case kInputLevel:
    case kNoiseGateThreshold:
    case kToneBass:
    case kToneMid:
    case kToneTreble:
    case kOutputLevel:
    case kChopRate: return kMidiKnob;
    case kNoiseGateActive:
    case kIRToggle:
    case kChopActive: return kMidiSwitch;
    default: return kMidiNotMappable; // settings (calibration, output mode, slim, EQ master)
  }
}

// The part of a parameter's range the GUI's knob covers, so a MIDI knob sweeps the same range.
void _MidiRange(int idx, double& lo, double& hi)
{
  lo = 0.0;
  hi = 1.0;
  if (idx == kInputLevel) { lo = 0.2; hi = 0.8; } // -12..+12 dB
  else if (idx == kOutputLevel) { lo = 0.2; hi = 0.65; } // -24..+12 dB
  else if (idx == kNoiseGateThreshold) { lo = 0.1; hi = 0.8; } // -90..-20 dB
}

std::string _DKDocsFolder(bool create)
{
  std::string docs;
#ifdef OS_WIN
  wchar_t* profile = _wgetenv(L"USERPROFILE");
  if (profile)
  {
    WDL_String p;
    UTF16ToUTF8(p, profile);
    docs = std::string(p.Get()) + "\\Documents";
  }
  const char sep = '\\';
#else
  const char* home = getenv("HOME");
  if (home)
    docs = std::string(home) + "/Documents";
  const char sep = '/';
#endif
  if (docs.empty())
    return "";
  const std::string app = docs + sep + "Deathknell Requiem";
  if (create)
  {
    _DKMakeDir(docs);
    _DKMakeDir(app);
  }
  return app + sep;
}

#if defined(APP_API) && defined(OS_WIN)
void _DKMidiCallback(double, std::vector<unsigned char>* message, void* user)
{
  if (message && user && !message->empty())
    static_cast<NeuralAmpModeler*>(user)->DKMidiBytes(message->data(), message->size());
}
#endif
} // namespace

void NeuralAmpModeler::_MidiInit()
{
  for (int i = 0; i < 128; i++)
  {
    mMidiParam[i] = kMidiOff;
    mMidiMode[i] = 0;
    mMidiPending[i] = -1;
    mMidiPresses[i] = 0;
    mMidiDown[i] = false;
  }
  _MidiLoad();
#if defined(APP_API) && defined(OS_WIN)
  _MidiOpenDevice(mMidiDevice);
#endif
}

void NeuralAmpModeler::ProcessMidiMsg(const IMidiMsg& msg)
{
  unsigned char b[3] = {msg.mStatus, msg.mData1, msg.mData2};
  DKMidiBytes(b, 3);
}

void NeuralAmpModeler::DKMidiBytes(const unsigned char* bytes, size_t size)
{
  if (size < 2)
    return;
  const int status = bytes[0] & 0xF0;
  const int channel = (bytes[0] & 0x0F) + 1;
  const int want = mMidiChannel.load();
  if (want != 0 && want != channel)
    return;
  if (status == 0xB0 && size >= 3)
    _MidiCC(bytes[1] & 0x7F, bytes[2] & 0x7F);
  else if (status == 0xC0)
  {
    const int program = bytes[1] & 0x7F;
    mMidiLastKind = 2;
    mMidiLastCC = program;
    mMidiSeq++;
    if (mMidiProgramChange.load())
      mMidiPCPending = program;
  }
}

void NeuralAmpModeler::_MidiCC(int cc, int value)
{
  mMidiLastKind = 1;
  mMidiLastCC = cc;
  mMidiLastValue = value;
  mMidiSeq++;

  int learn = mMidiLearn.load();
  if (learn != kMidiOff)
  {
    if (mMidiLearn.compare_exchange_strong(learn, kMidiOff))
    {
      for (int i = 0; i < 128; i++) // one CC per control
        if (mMidiParam[i].load() == learn)
          mMidiParam[i] = kMidiOff;
      mMidiMode[cc] = mMidiLearnMode.load();
      mMidiDown[cc] = value >= 64;
      mMidiParam[cc] = learn;
      mMidiChanged = true;
    }
    return;
  }
  const int idx = mMidiParam[cc].load();
  if (idx == kMidiOff)
    return;
  if (_MidiKindOf(idx) == kMidiSwitch && mMidiMode[cc].load() == 0)
  {
    // Toggle: each press of a footswitch (value going up past 64) flips the switch
    const bool down = value >= 64;
    const bool was = mMidiDown[cc].exchange(down);
    if (down && !was)
      mMidiPresses[cc]++;
  }
  else
    mMidiPending[cc] = value;
}

// On the GUI thread (OnIdle): apply what came in.
void NeuralAmpModeler::_MidiApply()
{
  for (int cc = 0; cc < 128; cc++)
  {
    const int idx = mMidiParam[cc].load();
    if (idx == kMidiOff || idx < 0 || idx >= kNumParams)
      continue;
    const EMidiKind kind = _MidiKindOf(idx);
    double v = -1.0;
    const int presses = mMidiPresses[cc].exchange(0);
    const int value = mMidiPending[cc].exchange(-1);
    if (presses % 2 == 1)
      v = GetParam(idx)->Value() > 0.5 ? 0.0 : 1.0;
    else if (value >= 0)
    {
      if (kind == kMidiSwitch)
        v = value >= 64 ? 1.0 : 0.0;
      else if (kind == kMidiThreeWay)
        v = std::round(value / 127.0 * 2.0) / 2.0;
      else
      {
        double lo, hi;
        _MidiRange(idx, lo, hi);
        v = lo + (hi - lo) * value / 127.0;
      }
    }
    if (v < 0.0 || std::fabs(GetParam(idx)->GetNormalized() - v) < 1e-9)
      continue;
    BeginInformHostOfParamChangeFromUI(idx);
    SendParameterValueFromUI(idx, v);
    EndInformHostOfParamChangeFromUI(idx);
    if (mWebView && mWebReady)
    {
      std::stringstream ss;
      ss << "{\"type\":\"param\",\"idx\":" << idx << ",\"value\":" << v << "}";
      _SendToWeb(ss.str());
    }
  }

  if (mMidiChanged.exchange(false))
  {
    _MidiSave();
    _MidiSendToWeb();
  }
  if (mWebView && mWebReady)
  {
    const int pc = mMidiPCPending.exchange(-1);
    if (pc >= 0)
      _SendToWeb("{\"type\":\"midiPC\",\"n\":" + std::to_string(pc) + "}");
    const int seq = mMidiSeq.load();
    if (seq != mMidiSeqSent)
    {
      mMidiSeqSent = seq;
      std::string text = mMidiLastKind.load() == 2
                           ? "Program change " + std::to_string(mMidiLastCC.load() + 1)
                           : "CC " + std::to_string(mMidiLastCC.load()) + " = " + std::to_string(mMidiLastValue.load());
      _SendToWeb("{\"type\":\"midiActivity\",\"text\":\"" + text + "\"}");
    }
  }
}

void NeuralAmpModeler::_MidiLoad()
{
  const std::string folder = _DKDocsFolder(false);
  if (folder.empty())
    return;
  nlohmann::json j;
  try
  {
    j = nlohmann::json::parse(_DKReadHead(folder + "midi.json", 1 << 20));
  }
  catch (...)
  {
    return;
  }
  if (!j.is_object())
    return;
  mMidiChannel = std::clamp(j.value("channel", 0), 0, 16);
  mMidiProgramChange = j.value("programChange", true);
  mMidiDevice = j.value("device", std::string("Off"));
  if (j.contains("map") && j["map"].is_array())
  {
    for (const auto& m : j["map"])
    {
      if (!m.is_object())
        continue;
      const int cc = m.value("cc", -1);
      const std::string name = m.value("param", std::string());
      if (cc < 0 || cc > 127)
        continue;
      for (int i = 0; i < kNumParams; i++)
      {
        if (name == GetParam(i)->GetName() && _MidiKindOf(i) != kMidiNotMappable)
        {
          mMidiParam[cc] = i;
          mMidiMode[cc] = m.value("hold", false) ? 1 : 0;
          break;
        }
      }
    }
  }
}

void NeuralAmpModeler::_MidiSave() const
{
  const std::string folder = _DKDocsFolder(true);
  if (folder.empty())
    return;
  nlohmann::json j;
  j["channel"] = mMidiChannel.load();
  j["programChange"] = mMidiProgramChange.load();
  j["device"] = mMidiDevice;
  j["map"] = nlohmann::json::array();
  for (int cc = 0; cc < 128; cc++)
  {
    const int idx = mMidiParam[cc].load();
    if (idx == kMidiOff)
      continue;
    nlohmann::json m;
    m["cc"] = cc;
    m["param"] = GetParam(idx)->GetName();
    m["hold"] = mMidiMode[cc].load() == 1;
    j["map"].push_back(m);
  }
  _DKWriteFile(folder + "midi.json", j.dump(2));
}

std::vector<std::string> NeuralAmpModeler::_MidiDeviceNames() const
{
  std::vector<std::string> names;
#if defined(APP_API) && defined(OS_WIN)
  try
  {
    RtMidiIn probe;
    const unsigned int n = probe.getPortCount();
    for (unsigned int i = 0; i < n; i++)
      names.push_back(probe.getPortName(i));
  }
  catch (...)
  {
  }
#endif
  return names;
}

void NeuralAmpModeler::_MidiOpenDevice(const std::string& name)
{
#if defined(APP_API) && defined(OS_WIN)
  mMidiIn.reset(); // closes the old port
  mMidiDevice = name.empty() ? "Off" : name;
  if (mMidiDevice == "Off")
    return;
  try
  {
    auto* in = new RtMidiIn();
    std::shared_ptr<void> holder(in, [](void* p) {
      auto* m = static_cast<RtMidiIn*>(p);
      try
      {
        m->cancelCallback();
        m->closePort();
      }
      catch (...)
      {
      }
      delete m;
    });
    const unsigned int n = in->getPortCount();
    for (unsigned int i = 0; i < n; i++)
    {
      if (in->getPortName(i) == mMidiDevice)
      {
        in->openPort(i, "Deathknell Requiem");
        in->setCallback(&_DKMidiCallback, this);
        in->ignoreTypes(true, true, true);
        mMidiIn = holder;
        return;
      }
    }
  }
  catch (...)
  {
  }
#else
  (void)name;
#endif
}

void NeuralAmpModeler::_MidiSendToWeb()
{
  if (!mWebView || !mWebReady)
    return;
  nlohmann::json j;
  j["type"] = "midi";
#if defined(APP_API) && defined(OS_WIN)
  j["standalone"] = true;
  j["device"] = mMidiDevice;
  j["deviceOpen"] = (bool)mMidiIn;
  j["devices"] = _MidiDeviceNames();
#else
  j["standalone"] = false;
#endif
  j["channel"] = mMidiChannel.load();
  j["pc"] = mMidiProgramChange.load();
  j["learn"] = mMidiLearn.load();
  nlohmann::json map = nlohmann::json::array();
  for (int cc = 0; cc < 128; cc++)
  {
    const int idx = mMidiParam[cc].load();
    if (idx != kMidiOff)
      map.push_back({cc, idx, mMidiMode[cc].load()});
  }
  j["map"] = map;
  _SendToWeb(j.dump());
}

// Settings > Audio device: what the standalone app is using (read from its settings file),
// sent again whenever it changes, e.g. after the audio settings window is closed.
void NeuralAmpModeler::_SendAudioInfoToWeb(bool force)
{
  if (!mWebView || !mWebReady)
    return;
  const auto now = std::chrono::steady_clock::now();
  if (!force && now - mAudioInfoLast < std::chrono::milliseconds(1000))
    return;
  mAudioInfoLast = now;
  nlohmann::json j;
  j["type"] = "audio";
  j["sr"] = (int)std::round(GetSampleRate());
  j["block"] = GetBlockSize();
#if defined(APP_API) && defined(OS_WIN)
  j["standalone"] = true;
  char base[MAX_PATH] = {0};
  if (SUCCEEDED(SHGetFolderPathA(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, base)))
  {
    const std::string ini = std::string(base) + "\\" + BUNDLE_NAME + "\\settings.ini";
    char buf[256];
    j["driver"] = GetPrivateProfileIntA("audio", "driver", 0, ini.c_str()) == 1 ? "ASIO" : "DirectSound";
    GetPrivateProfileStringA("audio", "indev", "", buf, sizeof(buf), ini.c_str());
    j["inDev"] = std::string(buf);
    GetPrivateProfileStringA("audio", "outdev", "", buf, sizeof(buf), ini.c_str());
    j["outDev"] = std::string(buf);
    j["in1"] = (int)GetPrivateProfileIntA("audio", "in1", 1, ini.c_str());
    j["out1"] = (int)GetPrivateProfileIntA("audio", "out1", 1, ini.c_str());
    j["out2"] = (int)GetPrivateProfileIntA("audio", "out2", 2, ini.c_str());
    j["buffer"] = (int)GetPrivateProfileIntA("audio", "buffer", 512, ini.c_str());
  }
#else
  j["standalone"] = false;
#endif
  std::string s;
  try
  {
    s = j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  }
  catch (...)
  {
    return;
  }
  if (force || s != mAudioInfoSent)
  {
    mAudioInfoSent = s;
    _SendToWeb(s);
  }
}

// Amp channels: when the "slot" parameter changes (the GUI's CLEAN / HEAVY RHYTHM / LEAD tabs,
// automation, a preset or MIDI), load that channel's capture.
void NeuralAmpModeler::_UpdateAmpSlot()
{
  const int want = std::clamp((int)std::lround(GetParam(kDKFirst + dk::pAmpSlot)->Value()), 0, 2);
  if (want == mActiveSlot)
    return;
  mActiveSlot = want;
  const WDL_String path(mSlotPaths[want].Get());
  if (path.GetLength() == 0)
    mShouldRemoveModel = true; // nothing loaded on this channel yet
  else if (strcmp(path.Get(), mNAMPath.Get()) != 0)
    _StageModel(path);
  mWebFilesDirty = true;
}
