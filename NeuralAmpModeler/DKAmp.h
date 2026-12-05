// Deathknell Requiem: built-in amps and cabinets (our own code, no captures needed).
//
// Amps:  Vigil Clean, Gravelord Heavy, Revenant Lead. Each is a chain of "tube stages"
//        (gain > tube-shaped clipping > the coupling filters between stages), a tone stack
//        (Bass / Mid / Treble), and a power amp (Presence, Depth, sag) with a Master volume.
//        The clipping runs 4x oversampled so high gain stays smooth instead of fizzy.
// Cabs:  five cabinets built from filters (speaker resonance, cone peaks, roll-off), with a
//        microphone you can move across the speaker (centre = bright, edge = dark), pull back
//        (close = more bass, far = more room), and swap (dynamic, ribbon, condenser).
#pragma once

#include "DKEffects.h"

namespace dk
{
// ---------------------------------------------------------------------------------------------
// 4x oversampling: zero-stuff up, 8th-order Butterworth low-pass on both sides of the clipping.
struct Oversampler4
{
  static constexpr int kFactor = 4;
  Biquad up[4], down[4];
  void Init(double baseRate)
  {
    static const double qs[4] = {0.5098, 0.6013, 0.9000, 2.5629};
    const double hi = baseRate * kFactor;
    const double fc = std::min(0.45 * baseRate, 20000.0);
    for (int i = 0; i < 4; i++)
    {
      up[i].LowPass(hi, fc, qs[i]);
      down[i].LowPass(hi, fc, qs[i]);
      up[i].Reset();
      down[i].Reset();
    }
  }
  void Clear()
  {
    for (int i = 0; i < 4; i++)
    {
      up[i].Reset();
      down[i].Reset();
    }
  }
  double Up(double x)
  {
    for (int i = 0; i < 4; i++)
      x = up[i].Process(x);
    return x;
  }
  double Down(double x)
  {
    for (int i = 0; i < 4; i++)
      x = down[i].Process(x);
    return x;
  }
};

// Tube-like clipping: the positive side (grid current) squashes earlier and harder than the
// negative side (cut-off), which gives the even harmonics of a real valve stage.
inline double TubeClip(double u)
{
  if (u >= 0.0)
    return std::tanh(u);
  return -1.5 * std::tanh(-u / 1.5);
}

// One preamp valve stage: gain, bias, clipping, then the coupling cap (high-pass) and the
// stray capacitance that softens the top (low-pass). Real stages invert, so we do too.
struct TubeStage
{
  OnePoleHP hp;
  Biquad lp;
  double gain = 10.0, bias = 0.15, dc = 0.0;
  void Init(double sr, double g, double b, double hpHz, double lpHz)
  {
    gain = g;
    bias = b;
    dc = TubeClip(bias);
    hp.Set(sr, hpHz);
    hp.Reset();
    lp.LowPass(sr, lpHz, 0.707);
    lp.Reset();
  }
  void Clear()
  {
    hp.Reset();
    lp.Reset();
  }
  double Process(double x) { return -lp.Process(hp.Process(TubeClip(x * gain + bias) - dc)); }
};

// Each amp's personality
struct AmpVoice
{
  double inHP;               // input high-pass (tightness), Hz
  double preMidF, preMidDb;  // a mid push before the gain stages
  double brightDb;           // bright cap: extra treble at low gain
  int stages;                // number of clipping stages
  double stageGain[4], stageBias[4], stageHP[4], stageLP[4];
  double gainMin, gainMax;   // GAIN knob range (multiplier before stage 2)
  double bassF, midF, trebleF; // tone stack centres
  double midCutDb;           // how deep the MID knob scoops at 0
  double powerDrive;         // power amp drive
  double sag;                // how much the supply sags on hard notes (0..1)
  double outTrim;            // level match between the three amps, dB
};

// Vigil Clean: two gentle stages, lots of headroom, sparkly top, breaks up only at the top of GAIN
static const AmpVoice kVigil = {35.0, 500.0, -1.0, 4.0, 2,
                                {2.2, 1.6, 0, 0}, {0.05, 0.08, 0, 0}, {25.0, 30.0, 0, 0}, {14000.0, 12000.0, 0, 0},
                                0.4, 6.0, 100.0, 420.0, 3000.0, 9.0, 0.6, 0.35, 2.0};
// Gravelord Heavy: tight modern high gain for down-tuned rhythm; the low end is trimmed before
// the gain so palm mutes stay punchy, then put back after the clipping
static const AmpVoice kGravelord = {140.0, 900.0, 3.0, 0.0, 4,
                                    {6.0, 4.0, 3.0, 1.5}, {0.18, 0.12, 0.10, 0.05}, {100.0, 160.0, 60.0, 30.0},
                                    {11000.0, 8000.0, 6500.0, 7000.0},
                                    0.02, 1.6, 90.0, 650.0, 2600.0, 12.0, 1.4, 0.15, -9.0};
// Revenant Lead: thick, smooth and singing; more mids and sustain, softer attack than Gravelord
static const AmpVoice kRevenant = {75.0, 800.0, 5.0, 0.0, 4,
                                   {7.0, 5.0, 3.5, 1.5}, {0.22, 0.15, 0.12, 0.06}, {70.0, 120.0, 50.0, 30.0},
                                   {8000.0, 5500.0, 5000.0, 6000.0},
                                   0.03, 2.2, 110.0, 800.0, 2400.0, 8.0, 1.1, 0.25, -8.0};

class Amp
{
public:
  void Init(double sr, const AmpVoice& voice)
  {
    mSR = sr;
    mVoice = &voice;
    const double hi = sr * Oversampler4::kFactor;
    mOS.Init(sr);
    mInHP.HighPass(sr, voice.inHP, 0.6);
    mPreMid.Peak(sr, voice.preMidF, 0.8, voice.preMidDb);
    for (int i = 0; i < voice.stages; i++)
      mStage[i].Init(hi, voice.stageGain[i], voice.stageBias[i], voice.stageHP[i], voice.stageLP[i]);
    mPowerHP.Set(sr, 35.0);
    mPowerLP.LowPass(sr, 13000.0, 0.707);
    mSagEnv = 0.0;
    mSagK = 1.0 - std::exp(-1.0 / (0.08 * sr));
    mGain.Init(sr, 0.03, 1.0);
    mMaster.Init(sr, 0.03, 1.0);
    mLast[0] = -1.0;
    Clear();
  }
  void Clear()
  {
    mOS.Clear();
    mInHP.Reset();
    mPreMid.Reset();
    mBright.Reset();
    for (auto& s : mStage)
      s.Clear();
    for (auto& b : mTone)
      b.Reset();
    mPres.Reset();
    mDepth.Reset();
    mPowerHP.Reset();
    mPowerLP.Reset();
    mSagEnv = 0.0;
  }
  // knobs 0..1: gain, bass, mid, treble, presence, depth, master
  void SetKnobs(const double* k)
  {
    bool changed = false;
    for (int i = 0; i < 7; i++)
      if (std::fabs(k[i] - mLast[i]) > 1e-5)
        changed = true;
    if (!changed)
      return;
    for (int i = 0; i < 7; i++)
      mLast[i] = k[i];
    const AmpVoice& v = *mVoice;
    // GAIN: an audio-taper pot between stage 1 and stage 2
    mGainTarget = v.gainMin * std::pow(v.gainMax / v.gainMin, k[0]);
    // bright cap: most treble lift with the gain low, none with it up full
    mBright.HighShelf(mSR, 2500.0, v.brightDb * (1.0 - k[0]));
    // tone stack: passive stacks only cut, so everything sits a little below 0 dB
    mTone[0].Peak(mSR, v.bassF, 0.7, -12.0 + 18.0 * k[1]);
    mTone[1].Peak(mSR, v.midF, 0.9, -v.midCutDb + (v.midCutDb + 5.0) * k[2]);
    mTone[2].HighShelf(mSR, v.trebleF, -12.0 + 18.0 * k[3]);
    // power amp: presence (top end) and depth (low resonance)
    mPres.HighShelf(mSR, 3800.0, -4.0 + 12.0 * k[4]);
    mDepth.Peak(mSR, 95.0, 1.1, 10.0 * k[5]);
    mMasterTarget = DbToGain(-30.0 + 36.0 * k[6] + v.outTrim);
    if (mFirst) // no fade-in from full volume on the very first block
    {
      mGain.v = mGainTarget;
      mMaster.v = mMasterTarget;
      mFirst = false;
    }
  }
  void Process(const double* in, double* out, size_t n)
  {
    const AmpVoice& v = *mVoice;
    constexpr int F = Oversampler4::kFactor;
    for (size_t s = 0; s < n; s++)
    {
      double x = mInHP.Process(in[s]);
      x = mPreMid.Process(x);
      x = mBright.Process(x);
      const double g = mGain.Next(mGainTarget);
      double acc = 0.0;
      for (int o = 0; o < F; o++)
      {
        double u = mOS.Up(o == 0 ? x * F : 0.0);
        u = mStage[0].Process(u) * g;
        for (int st = 1; st < v.stages; st++)
          u = mStage[st].Process(u);
        acc = mOS.Down(u); // keep the last of the 4 (decimation)
      }
      double y = acc;
      // tone stack
      for (auto& b : mTone)
        y = b.Process(y);
      // power amp: the supply sags a little on hard hits, which softens and compresses
      const double sagGain = 1.0 - v.sag * std::min(1.0, mSagEnv);
      double p = mDepth.Process(mPres.Process(y)) * v.powerDrive * sagGain;
      p = std::tanh(p);
      mSagEnv += (std::fabs(p) - mSagEnv) * mSagK;
      p = mPowerLP.Process(mPowerHP.Process(p));
      out[s] = p * mMaster.Next(mMasterTarget);
    }
  }

private:
  double mSR = 48000.0;
  const AmpVoice* mVoice = &kGravelord;
  Oversampler4 mOS;
  Biquad mInHP, mPreMid, mBright, mTone[3], mPres, mDepth, mPowerLP;
  OnePoleHP mPowerHP;
  TubeStage mStage[4];
  double mSagEnv = 0.0, mSagK = 0.001;
  double mGainTarget = 1.0, mMasterTarget = 1.0;
  double mLast[7] = {-1, -1, -1, -1, -1, -1, -1};
  bool mFirst = true;
  Smooth mGain, mMaster;
};

// For a loaded capture (.nam): the same Bass / Mid / Treble / Presence / Depth knobs as EQ
// after the capture, so the Amp tab works the same either way.
class CaptureTone
{
public:
  void Init(double sr)
  {
    mSR = sr;
    for (auto& b : mB)
      b.Reset();
    mLast[0] = -1.0;
    mMaster.Init(sr, 0.03, 1.0);
  }
  void SetKnobs(const double* k)
  {
    bool changed = false;
    for (int i = 1; i < 7; i++)
      if (std::fabs(k[i] - mLast[i]) > 1e-5)
        changed = true;
    if (!changed)
      return;
    for (int i = 0; i < 7; i++)
      mLast[i] = k[i];
    mB[0].Peak(mSR, 110.0, 0.7, -10.0 + 20.0 * k[1]);
    mB[1].Peak(mSR, 700.0, 0.8, -10.0 + 20.0 * k[2]);
    mB[2].HighShelf(mSR, 2800.0, -10.0 + 20.0 * k[3]);
    mB[3].HighShelf(mSR, 4500.0, -6.0 + 12.0 * k[4]);
    mB[4].Peak(mSR, 90.0, 1.1, 10.0 * k[5]);
    // with the knobs at their defaults the capture sounds as captured
    mMasterTarget = DbToGain(-24.0 + 36.0 * k[6]);
  }
  double Process(double x)
  {
    for (auto& b : mB)
      x = b.Process(x);
    return x * mMaster.Next(mMasterTarget);
  }

private:
  double mSR = 48000.0;
  Biquad mB[5];
  double mLast[7] = {-1, -1, -1, -1, -1, -1, -1};
  double mMasterTarget = 1.0;
  Smooth mMaster;
};

// ---------------------------------------------------------------------------------------------
// Cabinets

struct CabVoice
{
  double hpF;                 // where the low end stops
  double resF, resDb, resQ;   // the box + speaker resonance
  double boxF, boxDb;         // boxy / scooped low mids
  double coneF, coneDb;       // the cone's upper-mid bite
  double peakF, peakDb;       // speaker "fizz" peak just before the roll-off
  double lpF;                 // where the speaker stops (steep)
  double trim;                // level match, dB
};

static const CabVoice kCabs[5] = {
  // 4x12 Modern: closed back, tight thump, aggressive upper mids
  {70.0, 105.0, 5.0, 1.4, 420.0, -3.0, 2400.0, 4.0, 4200.0, 3.0, 5600.0, 0.0},
  // 4x12 Vintage: warm and woody, rounder top
  {75.0, 95.0, 4.0, 1.2, 750.0, 1.5, 1600.0, 3.0, 3400.0, 1.0, 4600.0, 0.0},
  // 2x12 Open Back: less low thump, airy
  {95.0, 120.0, 2.0, 1.0, 500.0, -1.0, 2000.0, 3.0, 4800.0, 2.0, 6200.0, 1.0},
  // 1x12 Combo: focused and a bit boxy
  {105.0, 135.0, 3.0, 1.8, 600.0, 2.5, 1800.0, 2.0, 3800.0, 1.0, 5000.0, 2.0},
  // 4x10 Punch: snappy, bright
  {85.0, 140.0, 3.5, 1.5, 380.0, -2.0, 3000.0, 5.0, 5200.0, 2.5, 6800.0, -1.0},
};

class Cab
{
public:
  static constexpr int kNumCabs = 5;
  void Init(double sr)
  {
    mSR = sr;
    mRefl.Init((size_t)(0.004 * sr) + 8);
    for (auto& b : mB)
      b.Reset();
    mLast[0] = -1.0;
  }
  void Clear()
  {
    for (auto& b : mB)
      b.Reset();
    mRefl.Clear();
  }
  // type 0..4, micX/micY 0..1 on the speaker face (0.5, 0.5 = dust cap), dist 0..1, mic 0..2
  void Set(int type, double micX, double micY, double dist, int mic)
  {
    const double v[5] = {(double)type, micX, micY, dist, (double)mic};
    bool changed = false;
    for (int i = 0; i < 5; i++)
      if (std::fabs(v[i] - mLast[i]) > 1e-5)
        changed = true;
    if (!changed)
      return;
    for (int i = 0; i < 5; i++)
      mLast[i] = v[i];
    const CabVoice& c = kCabs[std::clamp(type, 0, kNumCabs - 1)];
    // how far from the dust cap the mic points: 0 = centre (bright), 1 = edge of the cone (dark)
    const double dx = (micX - 0.5) * 2.0, dy = (micY - 0.5) * 2.0;
    const double r = std::clamp(std::sqrt(dx * dx + dy * dy), 0.0, 1.0);
    const double d = std::clamp(dist, 0.0, 1.0);
    mic = std::clamp(mic, 0, 2);
    const double lpMul = Lerp(1.3, 0.62, r);
    mB[0].HighPass(mSR, c.hpF, 0.75);
    mB[1].Peak(mSR, c.resF, c.resQ, c.resDb);
    mB[2].Peak(mSR, c.boxF, 0.9, c.boxDb);
    mB[3].Peak(mSR, c.coneF * Lerp(1.1, 0.85, r), 1.0, c.coneDb * Lerp(1.15, 0.6, r));
    mB[4].Peak(mSR, c.peakF * Lerp(1.1, 0.8, r), 2.2, c.peakDb * Lerp(1.3, 0.3, r));
    mB[5].LowPass(mSR, c.lpF * lpMul, 0.9);
    mB[6].LowPass(mSR, c.lpF * lpMul * 1.15, 0.6);
    // centre = more top, edge = smoother
    mB[7].HighShelf(mSR, 3000.0, Lerp(3.0, -5.0, r));
    // proximity effect: close mics get more low end (ribbons most of all)
    const double prox = (mic == 1 ? 7.0 : mic == 0 ? 4.5 : 2.5) * (1.0 - d) - 1.5 * d;
    mB[8].Peak(mSR, 160.0, 0.7, prox);
    // the mic itself
    if (mic == 0) // dynamic: presence bump, rolled-off extreme top
      mB[9].Peak(mSR, 5000.0, 1.4, 3.0);
    else if (mic == 1) // ribbon: dark and smooth
      mB[9].HighShelf(mSR, 3500.0, -5.0);
    else // condenser: open, a little air
      mB[9].HighShelf(mSR, 8000.0, 2.5);
    // distance: the far mic hears a reflection off the floor and loses a little top
    mB[10].HighShelf(mSR, 6000.0, -3.0 * d);
    mReflDelay = (0.0003 + 0.0027 * d) * mSR;
    mReflGain = 0.32 * d;
    mLevel = DbToGain(c.trim + 4.5 * r + 3.5 * d + (mic == 1 ? 1.0 : 0.0));
  }
  double Process(double x)
  {
    for (auto& b : mB)
      x = b.Process(x);
    mRefl.Push(x);
    if (mReflGain > 0.001)
      x = (x + mRefl.Read(mReflDelay) * mReflGain) / (1.0 + 0.5 * mReflGain);
    return x * mLevel;
  }

private:
  double mSR = 48000.0;
  Biquad mB[11];
  DelayLine mRefl;
  double mReflDelay = 10.0, mReflGain = 0.0, mLevel = 1.0;
  double mLast[5] = {-1, -1, -1, -1, -1};
};
} // namespace dk
