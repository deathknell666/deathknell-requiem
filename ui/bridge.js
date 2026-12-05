// Bridge between the Deathknell Requiem GUI (Main.dc.html) and the plugin engine (C++).
//
// GUI -> engine: IPlugSendMsg({type: ...}) - a function the plugin's web view injects.
// engine -> GUI: the plugin calls DK.recv({type: ...}).
// Opened in a normal browser (no plugin), everything still works as a mockup.

const DK = (() => {
  // Engine parameter indices (must match EParams in NeuralAmpModeler.h)
  const P = { input: 0, gateThreshold: 1, bass: 2, mid: 3, treble: 4, output: 5, gateActive: 6, eqActive: 7, irOn: 8, chopActive: 13, chopRate: 14 };

  // Pedals, EQ and FX: [gui key, default, type (0 knob, 1 switch, 2 three-way), scope (0 on, 1 vals, 2 per amp slot, 3 state)].
  // Filled in by tools/build_ui.py from kDKParams in NeuralAmpModeler/DKEffects.h; engine index = DK_FIRST + row.
  const DKP = /*DK_PARAMS*/[];
  const DK_FIRST = P.chopRate + 1;

  const clamp = (x) => Math.max(0, Math.min(1, x));
  const baseName = (path) => (path || '').split(/[\\/]/).pop();

  // GUI knob value (0..1, as the mockup uses) <-> engine parameter (normalized 0..1)
  // INPUT knob: -12..+12 dB in the GUI; engine range -20..+20 dB
  const inToEngine = (t) => ((-12 + 24 * t) + 20) / 40;
  const inFromEngine = (n) => clamp(((-20 + 40 * n) + 12) / 24);
  // OUTPUT knob: -24..+12 dB in the GUI; engine range -40..+40 dB
  const outToEngine = (t) => ((-24 + 36 * t) + 40) / 80;
  const outFromEngine = (n) => clamp(((-40 + 80 * n) + 24) / 36);
  // GATE knob: 0 = off, otherwise threshold -90..-20 dB; engine range -100..0 dB
  const gateToEngine = (t) => ((-90 + 70 * t) + 100) / 100;
  const gateFromEngine = (n) => clamp(((-100 + 100 * n) + 90) / 70);

  const state = { model: '', ir: '', inLvl: 0, outLvl: 0, live: false, models: [], modelIdx: -1, irs: [], irIdx: -1,
    tunerHz: 0, tunerSmooth: 0, userPresets: [], preset: 'Empty Grave',
    audio: null, midi: null, midiActivity: '', midiActivityAt: 0, midiPick: -1, midiHold: false };
  const tunerSent = { on: null, mute: null };

  // Capture tone types (from the .nam file's metadata), in the order the plugin sorts them
  const TYPES = [
    { key: 'clean', label: 'CLEAN', color: '#6fbf73' },
    { key: 'crunch', label: 'CRUNCH', color: '#e0b44a' },
    { key: 'overdrive', label: 'DRIVE', color: '#e08a3a' },
    { key: 'hi_gain', label: 'HIGH GAIN', color: '#e5484d' },
    { key: 'fuzz', label: 'FUZZ', color: '#b06ad9' },
    { key: '', label: 'OTHER', color: '#9aa1a8' }
  ];
  const typeOf = (key) => TYPES.find((t) => t.key === (key || '')) || TYPES[TYPES.length - 1];
  const sent = {}; // last normalized value sent for each param, to avoid echo loops
  let instance = null;

  const send = (o) => {
    if (typeof IPlugSendMsg === 'function') IPlugSendMsg(o);
  };

  const sendParam = (idx, value) => {
    value = clamp(value);
    if (sent[idx] !== undefined && Math.abs(sent[idx] - value) < 1e-6) return;
    sent[idx] = value;
    send({ type: 'param', idx, value });
  };

  // Work out the engine parameters from the GUI state and send any that changed.
  const pushFromGui = (st) => {
    st = st || {};
    const vals = st.vals || {};
    const on = Object.assign({ gate: true, cab: true }, st.on || {});
    const sk = 'a' + (st.slot ?? 1) + '_';
    const val = (id, def) => (vals[id] ?? def);
    // (the amp's knobs are their own engine parameters now, one set per channel: a0_gain, a1_gain, ...)
    const g = val('gate_Gate', 0.5);
    sendParam(P.gateActive, on.gate && g >= 0.01 ? 1 : 0);
    if (g >= 0.01) sendParam(P.gateThreshold, gateToEngine(g));
    sendParam(P.irOn, on.cab ? 1 : 0);
    sendParam(P.eqActive, 1);
    // Wraith chopper: CHOP footswitch (held) and the Speed knob (note value, 7 steps)
    sendParam(P.chopActive, st.wHeld && st.wHeld.chop ? 1 : 0);
    sendParam(P.chopRate, Math.round(val('wr_Speed', 0.84) * 6) / 6);
    // every pedal, the EQ and the FX
    DKP.forEach(([key, def, type, scope], i) => {
      let g;
      if (scope === 0) g = on[key] === undefined ? def : (on[key] ? 1 : 0);
      else if (scope === 1) g = val(key, def);
      else if (scope === 2) g = val(sk + key, def);
      else g = st[key] ?? def;
      if (type === 1) g = g ? 1 : 0;
      else if (type === 2) g = Math.max(0, Math.min(2, Math.round(g))) / 2;
      else if (type === 3) g = Math.max(0, Math.min(5, Math.round(g))) / 5;
      sendParam(DK_FIRST + i, g);
    });
  };

  // Apply an engine parameter (from the host, automation or a preset) to the GUI state.
  const applyParam = (idx, n) => {
    sent[idx] = n;
    if (!instance) return;
    instance.setState((s) => {
      s = s || {};
      const vals = Object.assign({}, s.vals || {});
      const on = Object.assign({}, s.on || {});
      const sk = 'a' + (s.slot ?? 1) + '_';
      if (idx === P.gateThreshold) vals.gate_Gate = Math.max(0.01, gateFromEngine(n));
      else if (idx === P.gateActive) on.gate = n >= 0.5;
      else if (idx === P.irOn) on.cab = n >= 0.5;
      else if (idx === P.chopRate) vals.wr_Speed = n;
      else if (idx === P.chopActive) return { wHeld: Object.assign({}, s.wHeld || {}, { chop: n >= 0.5 }) };
      else if (idx >= DK_FIRST && idx < DK_FIRST + DKP.length) {
        const [key, , type, scope] = DKP[idx - DK_FIRST];
        if (scope === 0) on[key] = n >= 0.5;
        else if (scope === 1) vals[key] = n;
        else if (scope === 2) vals[sk + key] = n;
        else return { [key]: type === 2 ? Math.round(n * 2) : type === 3 ? Math.round(n * 5) : n };
      }
      else return null;
      return { vals, on };
    });
  };


  // ---- Presets -------------------------------------------------------------------------
  // Factory presets: only what differs from the defaults. Keys are the GUI keys of the pedals
  // (see DKP), plus gateDb (gate threshold, dB, or null for off), bass/mid/treble (0..10).
  const FACTORY = [
    { name: 'Empty Grave', p: { slot: 1 } },
    { name: 'Last Rites', p: { slot: 1, gateDb: -62, drive: 1, drive_Drive: 0.08, drive_Tone: 0.55, drive_Level: 0.9, eq_lc: 0.3, eq_lm: 0.44, eq_hm: 0.56, eq_hc: 0.82, pres: 0.56, doubler: 1, dbl_Delay: 0.3, reverb: 1, reverb_Size: 0.3, reverb_Decay: 0.25, reverb_Mix: 0.1 } },
    { name: 'Funeral March', p: { slot: 1, gateDb: -65, drive: 1, drive_Drive: 0.45, drive_Tone: 0.45, drive_Level: 0.75, eq_lo: 0.62, eq_hi: 0.44, eq_hc: 0.7, delay: 1, delay_Time: 1 / 6, delay_Fdbk: 0.3, delay_Mix: 0.15, reverb: 1, reverb_Size: 0.85, reverb_Decay: 0.7, reverb_Mix: 0.25 } },
    { name: 'Gravedigger Lead', p: { slot: 2, gateDb: -70, boost: 1, boost_Gain: 0.6, drive: 1, drive_Drive: 0.35, drive_Tone: 0.6, drive_Level: 0.8, eq_hm: 0.6, delay: 1, delay_Time: 2 / 6, delay_Fdbk: 0.35, delay_Mix: 0.22, reverb: 1, reverb_Size: 0.6, reverb_Mix: 0.15 } },
    { name: 'Toll of Doom', p: { slot: 1, gateDb: -55, gateHard: 1, pitch: 1, pitch_Shift: 0, pitch_Mix: 0.5, boost: 1, boost_Gain: 0.4, eq_lc: 0.15, eq_lo: 0.6, eq_hc: 0.75 } },
    { name: 'Whammy from the Crypt', p: { slot: 2, pitch: 1, pitch_Shift: 1, pitch_Mix: 1, drive: 1, drive_Drive: 0.25, drive_Level: 0.85, delay: 1, delay_Time: 0.5, delay_Mix: 0.18, reverb: 1, reverb_Mix: 0.12 } },
    { name: 'Banshee Wail', p: { slot: 2, gateDb: -60, wtrash: 1, wOct: 1, wr_Octave: 0.7, wr_Square: 0.8, wr_Detune: 0.35, wah: 1, wah_Pedal: 0.7, wah_Q: 0.6, delay: 1, delay_Time: 0.5, delay_Fdbk: 0.3, delay_Mix: 0.2 } },
    { name: 'Requiem Clean', p: { slot: 0, gateDb: -80, comp: 1, comp_Sustain: 0.45, comp_Attack: 0.5, schorus: 1, schorus_Rate: 0.25, schorus_Depth: 0.4, schorus_Mix: 0.35, reverb: 1, reverb_Size: 0.55, reverb_Decay: 0.45, reverb_Mix: 0.2, eq_hi: 0.56 } },
    { name: 'Séance', p: { slot: 0, reverb_Shimmer: 0.35, gateDb: -75, comp: 1, comp_Sustain: 0.5, chorus: 1, chorus_Rate: 0.25, chorus_Depth: 0.5, chorus_Mix: 0.4, schorus: 1, schorus_Mix: 0.35, delay: 1, delay_Time: 2 / 6, delay_Fdbk: 0.45, delay_Mix: 0.3, reverb: 1, reverb_Size: 0.9, reverb_Decay: 0.8, reverb_Mix: 0.35 } },
    { name: 'Phantom Phase', p: { slot: 0, phaser: 1, phaser_Rate: 0.2, phaser_Depth: 0.75, delay: 1, delay_Time: 0.5, delay_Fdbk: 0.25, delay_Mix: 0.15 } },
    { name: 'Vortex of Souls', p: { slot: 1, flanger: 1, flanger_Rate: 0.12, flanger_Depth: 0.8, flanger_Fdbk: 0.6, reverb: 1, reverb_Size: 0.7, reverb_Mix: 0.2 } },
    { name: 'Choir of the Dead', p: { slot: 0, reverb_Shimmer: 0.5, chorus: 1, chorus_Rate: 0.3, chorus_Depth: 0.6, chorus_Mix: 0.5, schorus: 1, schorus_Mix: 0.4, delay: 1, delay_Time: 1 / 6, delay_Fdbk: 0.4, delay_Mix: 0.2, reverb: 1, reverb_Size: 0.95, reverb_Decay: 0.9, reverb_Mix: 0.4 } },
    { name: 'Catacomb Drone', p: { slot: 0, reverb_Shimmer: 0.7, comp: 1, comp_Sustain: 0.8, delay: 1, delay_Time: 0, delay_Fdbk: 0.6, delay_Mix: 0.3, reverb: 1, reverb_Size: 1, reverb_Decay: 1, reverb_Mix: 0.5, eq_hc: 0.6 } }
  ];
  // Normalized engine values for a factory preset: defaults, then the preset's own settings.
  const presetValues = (p) => {
    const v = {};
    v[P.input] = 0.5; v[P.output] = 0.5;
    v[P.bass] = (p.bass ?? 5) / 10; v[P.mid] = (p.mid ?? 5) / 10; v[P.treble] = (p.treble ?? 5) / 10;
    const gdb = p.gateDb === undefined ? -80 : p.gateDb;
    v[P.gateActive] = gdb === null ? 0 : 1;
    v[P.gateThreshold] = ((gdb === null ? -80 : gdb) + 100) / 100;
    v[P.eqActive] = 1; v[P.irOn] = 1; v[P.chopRate] = 5 / 6;
    DKP.forEach(([key, def, type], i) => {
      let g = p[key] ?? def;
      if (type === 1) g = g ? 1 : 0;
      else if (type === 2) g = Math.max(0, Math.min(2, Math.round(g))) / 2;
      else if (type === 3) g = Math.max(0, Math.min(5, Math.round(g))) / 5;
      v[DK_FIRST + i] = g;
    });
    return v;
  };
  const applyFactory = (preset) => {
    const v = presetValues(preset.p);
    Object.keys(v).forEach((k) => { const idx = +k; sendParam(idx, v[k]); applyParam(idx, v[k]); });
    state.preset = preset.name;
    if (instance) instance.forceUpdate();
  };
  const allPresets = () => FACTORY.map((f) => ({ name: f.name, factory: true })).concat(state.userPresets.map((n) => ({ name: n, factory: false })));
  const loadPreset = (item) => {
    if (item.factory) applyFactory(FACTORY.find((f) => f.name === item.name));
    else { send({ type: 'loadPreset', name: item.name }); state.preset = item.name; if (instance) instance.forceUpdate(); }
  };
  const stepPreset = (dir) => {
    const list = allPresets();
    let i = list.findIndex((x) => x.name === state.preset);
    i = i < 0 ? 0 : (i + dir + list.length) % list.length;
    loadPreset(list[i]);
  };

  // Small pop-up menus and the "save preset" box (plain DOM, on top of the GUI)
  let popup = null;
  const closePopup = () => { if (popup) { popup.remove(); popup = null; } };
  const popupBox = (x, y, width) => {
    closePopup();
    popup = document.createElement('div');
    popup.setAttribute('style', 'position: fixed; z-index: 9999; width: ' + width + 'px; max-height: 70vh; overflow-y: auto; padding: 6px 0; background: #15171b; border: 3px solid #0b0b0c; border-radius: 6px; box-shadow: 4px 4px 0 #0b0b0c; font-family: "IBM Plex Sans", sans-serif; font-size: 13px; color: #e9e2d6');
    popup.style.left = Math.max(4, Math.min(x, window.innerWidth - width - 8)) + 'px';
    popup.style.top = y + 'px';
    document.body.appendChild(popup);
    return popup;
  };
  const popupHead = (text) => {
    const h = document.createElement('div');
    h.textContent = text;
    h.setAttribute('style', 'padding: 6px 14px 4px; font-family: "IBM Plex Mono", monospace; font-size: 10px; letter-spacing: 0.14em; color: #9aa1a8');
    popup.appendChild(h);
  };
  const popupItem = (text, on, fn) => {
    const it = document.createElement('div');
    it.textContent = (on ? '✓ ' : ' ') + text;
    it.setAttribute('style', 'padding: 6px 14px; cursor: pointer; white-space: nowrap; overflow: hidden; text-overflow: ellipsis');
    it.onmouseenter = () => { it.style.background = '#3d434f'; };
    it.onmouseleave = () => { it.style.background = ''; };
    it.onclick = (e) => { e.stopPropagation(); closePopup(); fn(); };
    popup.appendChild(it);
  };
  const presetMenu = (e) => {
    const r = e.currentTarget.getBoundingClientRect();
    const zoom = parseFloat((document.getElementById('app') || {}).style?.zoom || '1') || 1;
    popupBox(r.left * zoom, (r.bottom + 4) * zoom, 260);
    popupHead('FACTORY PRESETS');
    FACTORY.forEach((f) => popupItem(f.name, f.name === state.preset, () => applyFactory(f)));
    popupHead('YOUR PRESETS');
    if (!state.userPresets.length) {
      const none = document.createElement('div');
      none.textContent = typeof IPlugSendMsg === 'function' ? 'None yet. Click Save to keep your sound.' : 'Saved presets appear here in the plugin.';
      none.setAttribute('style', 'padding: 4px 14px 8px; color: #6c7379; font-size: 12px');
      popup.appendChild(none);
    }
    state.userPresets.forEach((n) => popupItem(n, n === state.preset, () => loadPreset({ name: n, factory: false })));
  };
  const saveBox = (e) => {
    const r = e.currentTarget.getBoundingClientRect();
    const zoom = parseFloat((document.getElementById('app') || {}).style?.zoom || '1') || 1;
    popupBox(r.left * zoom - 200, (r.bottom + 4) * zoom, 280);
    popupHead('SAVE PRESET AS');
    const row = document.createElement('div');
    row.setAttribute('style', 'display: flex; gap: 6px; padding: 4px 12px 8px');
    const input = document.createElement('input');
    input.value = FACTORY.some((f) => f.name === state.preset) ? '' : state.preset;
    input.placeholder = 'Preset name';
    input.maxLength = 60;
    input.setAttribute('style', 'flex: 1; min-width: 0; height: 30px; padding: 0 8px; background: #0b0b0c; color: #e9e2d6; border: 1px solid #4a5158; border-radius: 4px; font-size: 13px');
    const ok = document.createElement('button');
    ok.textContent = 'Save';
    ok.setAttribute('style', 'height: 30px; padding: 0 12px; background: #d9b46a; color: #1b1e21; border: 0; border-radius: 4px; font-weight: 700; cursor: pointer');
    const doSave = () => {
      const name = input.value.replace(/[<>:"\/\\|?*\u0000-\u001f]/g, '').trim();
      if (!name) { input.focus(); return; }
      send({ type: 'savePreset', name });
      state.preset = name;
      if (!state.userPresets.includes(name)) state.userPresets = state.userPresets.concat([name]);
      closePopup();
      if (instance) instance.forceUpdate();
    };
    ok.onclick = (ev) => { ev.stopPropagation(); doSave(); };
    input.onkeydown = (ev) => { ev.stopPropagation(); if (ev.key === 'Enter') doSave(); if (ev.key === 'Escape') closePopup(); };
    row.appendChild(input);
    row.appendChild(ok);
    popup.appendChild(row);
    setTimeout(() => input.focus(), 0);
  };
  document.addEventListener('mousedown', (e) => { if (popup && !popup.contains(e.target)) closePopup(); });

  // ---- MIDI ----------------------------------------------------------------------------
  // Every control a MIDI controller can drive, in signal-chain order: [group, name, param index, kind]
  // (kind: 0 knob, 1 switch, 2 three-way switch)
  const GROUP = (key) => {
    const pre = key.split('_')[0];
    return ({ pitch: 'Knell Shift', wah: 'Weeping Widow', wtrash: 'Bonegrinder', wr: 'Bonegrinder', wOct: 'Bonegrinder', slot: 'Amp', a0: 'Vigil Clean', a1: 'Gravelord Heavy', a2: 'Revenant Lead', cabType: 'Cab', mic: 'Cab', micType: 'Cab', comp: 'Casket',
      drive: 'Gravedigger', boost: 'Resurrect', phaser: 'Phantom', chorus: 'Choir', flanger: 'Vortex', pres: 'Amp', eq: 'EQ', c: 'Cab',
      doubler: 'Doubler', dbl: 'Doubler', schorus: 'Twin Spirits', delay: 'Echo Tomb', reverb: 'Catacomb', fx: 'FX', gateHard: 'Toll Gate', m: 'Master' })[pre] || 'Other';
  };
  const NAME = { wah_Pedal: 'Treadle', wtrash: 'Trash on/off', wr_Detune: 'Detune', wr_Square: 'Square', wr_Octave: 'Octave', wOct: 'Octave mode',
    pres: 'Presence', eq_lc: 'Low cut', eq_lo: 'Low', eq_lm: 'Low mid', eq_hm: 'High mid', eq_hi: 'High', eq_hc: 'High cut',
    c_mix: 'Mix', c_lvl: 'Level', c_room: 'Room', dbl_Delay: 'L/R delay', fx_Volume: 'Volume', gateHard: 'Hard / soft', m_In: 'Input', m_Out: 'Output',
    drive_Drive: 'Drive', cabType: 'Cab model', mic_X: 'Mic left / right', mic_Y: 'Mic up / down', mic_Dist: 'Mic distance', micType: 'Mic type', reverb_Shimmer: 'Shimmer', drive_Bright: 'Bright switch', slot: 'Channel (Vigil / Gravelord / Revenant)', boost_Gain: 'Gain', flanger_Fdbk: 'Feedback', delay_Fdbk: 'Feedback' };
  const midiControls = () => {
    const list = [
      ['Toll Gate', 'On/Off', P.gateActive, 1], ['Toll Gate', 'Gate', P.gateThreshold, 0],
      ['Bonegrinder', 'Chop footswitch', P.chopActive, 1], ['Bonegrinder', 'Speed', P.chopRate, 0],
      ['Cab', 'On/Off', P.irOn, 1]
    ];
    DKP.forEach(([key, , type], i) => {
      const name = NAME[key] || (type === 1 ? 'On/Off' : (key.split('_')[1] || key));
      list.push([GROUP(key), name.charAt(0).toUpperCase() + name.slice(1), DK_FIRST + i, type === 3 ? 0 : type]);
    });
    const ORDER = ['Toll Gate', 'Knell Shift', 'Weeping Widow', 'Bonegrinder', 'Casket', 'Gravedigger', 'Resurrect', 'Phantom', 'Choir', 'Vortex',
      'Amp', 'Vigil Clean', 'Gravelord Heavy', 'Revenant Lead', 'EQ', 'Cab', 'Doubler', 'Twin Spirits', 'Echo Tomb', 'Catacomb', 'FX', 'Master', 'Other'];
    return list.sort((a, b) => ORDER.indexOf(a[0]) - ORDER.indexOf(b[0]));
  };
  const controlOf = (idx) => midiControls().find((c) => c[2] === idx);
  const controlName = (idx) => { const c = controlOf(idx); return c ? c[0] + ' · ' + c[1] : 'Control ' + idx; };
  const zoomOf = () => parseFloat((document.getElementById('app') || {}).style?.zoom || '1') || 1;
  const controlMenu = (e) => {
    const r = e.currentTarget.getBoundingClientRect();
    const zoom = zoomOf();
    popupBox(r.left * zoom, (r.bottom + 4) * zoom, 300);
    let group = '';
    midiControls().forEach(([g, name, idx, kind]) => {
      if (g !== group) { group = g; popupHead(g.toUpperCase()); }
      popupItem(name, idx === state.midiPick, () => {
        state.midiPick = idx;
        state.midiHold = idx === P.chopActive; // the chop footswitch works while held
        if (instance) instance.forceUpdate();
      });
    });
  };
  const deviceMenu = (e) => {
    const r = e.currentTarget.getBoundingClientRect();
    const zoom = zoomOf();
    popupBox(r.left * zoom, (r.bottom + 4) * zoom, 300);
    const m = state.midi || {};
    popupHead('MIDI CONTROLLER');
    popupItem('Off', (m.device || 'Off') === 'Off', () => send({ type: 'midiSettings', device: 'Off' }));
    (m.devices || []).forEach((d) => popupItem(d, d === m.device, () => send({ type: 'midiSettings', device: d })));
    if (!(m.devices || []).length) {
      const none = document.createElement('div');
      none.textContent = 'No MIDI controller found. Plug it in, then click Refresh.';
      none.setAttribute('style', 'padding: 4px 14px 8px; color: #6c7379; font-size: 12px; white-space: normal');
      popup.appendChild(none);
    }
    popupItem('↻ Refresh list', false, () => send({ type: 'midiRefresh' }));
  };
  const segStyle = (on) => 'height: 30px; padding: 0 11px; border: 0; font-size: 12px; ' + (on ? 'background: #15171b; color: #e9e2d6; font-weight: 700;' : 'background: #c9ced3; color: #2a2d33;');
  const midiVals = (accent) => {
    const m = state.midi || { standalone: false, channel: 0, pc: true, learn: -1, map: [] };
    const learning = m.learn >= 0;
    const pick = state.midiPick >= 0 ? controlOf(state.midiPick) : null;
    const pickIsSwitch = !!pick && pick[3] === 1;
    const rows = (m.map || []).map(([cc, idx, hold]) => {
      const c = controlOf(idx);
      return {
        cc: 'CC ' + cc, name: controlName(idx), isSwitch: !!c && c[3] === 1, mode: hold ? 'Hold' : 'Toggle',
        toggleMode: () => send({ type: 'midiMode', cc, hold: !hold }),
        remove: () => send({ type: 'midiRemove', cc })
      };
    }).sort((a, b) => parseInt(a.cc.slice(3)) - parseInt(b.cc.slice(3)));
    const recent = Date.now() - state.midiActivityAt < 400;
    const v = {
      showDevice: !!m.standalone,
      hostNote: m.standalone ? '' : 'In Reaper, MIDI reaches the plugin from the track: arm the track, set its input to your MIDI controller (or All MIDI inputs) and turn on monitoring. Use MIDI channel 1.',
      deviceText: m.standalone ? ((m.device || 'Off') === 'Off' ? 'Off (pick your controller)' : m.device + (m.deviceOpen ? '' : ' (not found)')) : '',
      pickDevice: (e) => deviceMenu(e),
      channelText: m.channel ? 'Ch ' + m.channel : 'Omni',
      chPrev: () => send({ type: 'midiSettings', channel: ((m.channel || 0) + 16) % 17 }),
      chNext: () => send({ type: 'midiSettings', channel: ((m.channel || 0) + 1) % 17 }),
      pcOptions: [['On', true], ['Off', false]].map(([label, val]) => ({ label, pick: () => send({ type: 'midiSettings', pc: val }), style: segStyle(!!m.pc === val) })),
      pcHelp: 'Program change 1 to ' + FACTORY.length + ' load the factory presets, ' + (FACTORY.length + 1) + ' and up your own presets.',
      activity: state.midiActivity ? 'Last received: ' + state.midiActivity : 'Nothing received yet',
      activityColor: recent ? '#6fbf73' : (state.midiActivity ? '#3d6b40' : '#4a5158'),
      pickText: pick ? pick[0] + ' · ' + pick[1] : 'Pick a knob or switch…',
      pickIsSwitch,
      pickControl: (e) => controlMenu(e),
      modeOptions: [['Toggle', false], ['Hold', true]].map(([label, val]) => ({ label, pick: () => { state.midiHold = val; if (instance) instance.forceUpdate(); }, style: segStyle(state.midiHold === val) })),
      learnText: learning ? 'Cancel' : 'Learn',
      learn: () => {
        if (learning) send({ type: 'midiLearn', idx: -1 });
        else if (state.midiPick >= 0) send({ type: 'midiLearn', idx: state.midiPick, hold: pickIsSwitch && state.midiHold });
      },
      learnStyle: 'height: 34px; padding: 0 16px; border: 3px solid #0b0b0c; border-radius: 5px; box-shadow: 2px 2px 0 #0b0b0c; font-family: \'Cinzel\', Georgia, serif; font-weight: 700; font-size: 13px; '
        + (learning ? 'background: #e5484d; color: #15171b;' : state.midiPick >= 0 ? 'background: ' + accent + '; color: #15171b;' : 'background: #6c7379; color: #2a2d33;'),
      status: learning ? 'Listening for ' + controlName(m.learn) + '… move a knob or press a footswitch on your controller.'
        : (state.midiPick >= 0 ? 'Click Learn, then move a knob or press a footswitch on your controller.' : 'Pick a control, click Learn, then move a knob or press a footswitch on your controller.'),
      rows,
      clear: () => send({ type: 'midiClear' })
    };
    v.empty = rows.length === 0;
    v.hasRows = !v.empty;
    return v;
  };
  const audioVals = (old) => {
    const a = state.audio;
    if (!a) return old;
    const ms = (n) => (a.sr > 0 ? ' (' + (n / a.sr * 1000).toFixed(1) + ' ms)' : '');
    if (!a.standalone) {
      return Object.assign({}, old, {
        rows: [{ label: 'Sample rate', value: a.sr + ' Hz' }, { label: 'Block size', value: a.block + ' samples' + ms(a.block) }],
        canOpen: false, open: () => {},
        note: 'Inside Reaper (or any DAW) the audio interface, the ASIO driver and the buffer size are set in the DAW. In Reaper: Options › Preferences › Audio › Device.'
      });
    }
    const asio = a.driver === 'ASIO';
    const rows = [{ label: 'Driver', value: a.driver || '–' }];
    if (asio) rows.push({ label: 'Interface', value: a.outDev || '–' });
    else { rows.push({ label: 'Input device', value: a.inDev || '–' }); rows.push({ label: 'Output device', value: a.outDev || '–' }); }
    rows.push({ label: 'Guitar input', value: 'Input ' + (a.in1 || 1) });
    rows.push({ label: 'Outputs', value: (a.out1 || 1) + ' + ' + (a.out2 || 2) });
    rows.push({ label: 'Sample rate', value: a.sr + ' Hz' });
    rows.push({ label: 'Buffer size', value: (a.buffer || a.block) + ' samples' + ms(a.buffer || a.block) });
    return Object.assign({}, old, { rows, canOpen: true, open: () => send({ type: 'audioSettings' }) });
  };

  // ---- Tuner ---------------------------------------------------------------------------
  const NOTE_NAMES = ['C', 'C#', 'D', 'D#', 'E', 'F', 'F#', 'G', 'G#', 'A', 'A#', 'B'];
  const tunerFields = (hz, ref, mute, accent) => {
    const title = 'TUNER' + (mute ? ' · OUTPUT MUTED' : '');
    if (!(hz > 20)) {
      return { note: '–', oct: '', title, color: '#6c7379', text: 'Play a single open string', footer: 'Tuner: –',
        needle: 'position: absolute; top: 2px; bottom: 2px; width: 4px; border-radius: 2px; background: #4a5158; left: calc(50% - 2px);' };
    }
    const midiF = 69 + 12 * Math.log2(hz / ref);
    const midi = Math.round(midiF);
    const cents = Math.round((midiF - midi) * 100);
    const inTune = Math.abs(cents) <= 3;
    const color = inTune ? '#6fbf73' : accent;
    const note = NOTE_NAMES[((midi % 12) + 12) % 12];
    return {
      note, oct: String(Math.floor(midi / 12) - 1), title, color,
      needle: 'position: absolute; top: 2px; bottom: 2px; width: 4px; border-radius: 2px; background: ' + color + '; left: calc(' + (50 + Math.max(-50, Math.min(50, cents))) + '% - 2px); transition: left 80ms;',
      text: hz.toFixed(1) + ' Hz · ' + (inTune ? 'in tune' : Math.abs(cents) + ' cents ' + (cents < 0 ? 'flat' : 'sharp')) + ' · A = ' + ref + ' Hz',
      footer: 'Tuner: ' + note + ' ' + (cents > 0 ? '+' : '') + cents + '¢'
    };
  };

  const recv = (msg) => {
    if (!msg) return;
    if (msg.type === 'state') {
      state.live = true;
      if (msg.windowScale) state.windowScale = msg.windowScale;
      state.model = msg.model || '';
      state.ir = msg.ir || '';
      (msg.params || []).forEach((n, idx) => applyParam(idx, n));
    } else if (msg.type === 'param') {
      applyParam(msg.idx, msg.value);
    } else if (msg.type === 'files') {
      state.model = msg.model || '';
      state.ir = msg.ir || '';
      if (typeof msg.modelIdx === 'number') state.modelIdx = msg.modelIdx;
      if (typeof msg.irIdx === 'number') state.irIdx = msg.irIdx;
      if (Array.isArray(msg.slots)) state.slots = msg.slots;
    } else if (msg.type === 'modelList' || msg.type === 'irList') {
      const key = msg.type === 'modelList' ? 'models' : 'irs';
      state[key] = (msg.reset ? [] : state[key]).concat(msg.items || []);
    } else if (msg.type === 'midi') {
      state.midi = msg;
    } else if (msg.type === 'midiActivity') {
      state.midiActivity = msg.text || '';
      state.midiActivityAt = Date.now();
      if (instance && (instance.state || {}).view === 'settings') instance.forceUpdate();
      return;
    } else if (msg.type === 'midiPC') {
      const list = allPresets();
      if (msg.n >= 0 && msg.n < list.length) loadPreset(list[msg.n]);
      return;
    } else if (msg.type === 'audio') {
      state.audio = msg;
    } else if (msg.type === 'presetLoaded') {
      if (msg.name) state.preset = msg.name;
      if (instance) instance.forceUpdate();
    } else if (msg.type === 'presetList') {
      state.userPresets = (msg.reset ? [] : state.userPresets).concat(msg.items || []);
    } else if (msg.type === 'tuner') {
      const hz = msg.hz || 0;
      // smooth the reading a little so the needle doesn't jitter
      state.tunerSmooth = hz > 0 && state.tunerSmooth > 0 && Math.abs(Math.log2(hz / state.tunerSmooth)) < 0.03 ? state.tunerSmooth * 0.6 + hz * 0.4 : hz;
      state.tunerHz = state.tunerSmooth;
    } else if (msg.type === 'meters') {
      state.inLvl = msg.in || 0;
      state.outLvl = msg.out || 0;
      state.gateGR = msg.gate || 0; // gate gain reduction in dB: 0 = open, very negative = shut
      // diagnostics shown in the footer
      state.engineOn = msg.engineOn || '';
      if (msg.preLive) state.preDb = msg.preDb || 0;
      return; // the GUI's animation timer redraws meters
    }
    if (instance) instance.forceUpdate();
  };

  // Peak (linear) -> 0..1 bar height on a -60..0 dB scale
  const lvl = (x) => (x <= 0.000001 ? 0 : clamp((20 * Math.log10(x) + 60) / 60));
  const bar = (h) => {
    const pc = Math.round(Math.max(0.04, h) * 100);
    return 'width: 7px; height: ' + pc + '%; border-radius: 2px; background: ' + (pc > 88 ? '#e5484d' : pc > 70 ? '#e0b44a' : '#6fbf73') + ';';
  };

  const wrap = (Base) => class extends Base {
    componentDidMount() {
      instance = this;
      if (super.componentDidMount) super.componentDidMount();
      // Ask the plugin for its state. The first replies can be lost while the page is still
      // loading, so keep asking until the state arrives.
      send({ type: 'ready' });
      const retry = setInterval(() => {
        if (state.live || typeof IPlugSendMsg !== 'function') clearInterval(retry);
        else send({ type: 'ready' });
      }, 400);
    }
    componentWillUnmount() {
      if (super.componentWillUnmount) super.componentWillUnmount();
      instance = null;
    }
    componentDidUpdate() {
      if (!state.live) return;
      pushFromGui(this.state);
      const st = this.state || {};
      const on = st.view === 'tuner';
      const mute = ((st.opt && st.opt.mute) || 'On') === 'On';
      if (on !== tunerSent.on || mute !== tunerSent.mute) {
        tunerSent.on = on;
        tunerSent.mute = mute;
        send({ type: 'tuner', on, mute });
      }
    }
    renderVals() {
      const v = super.renderVals() || {};
      const plugin = typeof IPlugSendMsg === 'function';
      v.engine = {
        modelHead: state.model ? 'AMP CAPTURE (.NAM)' : 'BUILT-IN AMP',
        hasCapture: !!state.model,
        clearModel: () => send({ type: 'clearModel' }),
        modelText: state.model ? baseName(state.model) : 'Built-in ' + ((v.slot && v.slot.name) || 'amp') + ' amp. Load a .nam capture to use it on this channel instead.',
        irText: state.ir ? baseName(state.ir) : (plugin ? 'No IR loaded yet. Click "Load IR file…" and pick a cab .wav file.' : (v.cabCur && v.cabCur.ir) || ''),
        loadModel: () => send({ type: 'loadModel' }),
        loadIR: () => { this.setState({ cabType: 5 }); send({ type: 'loadIR' }); },
        prevModel: () => send({ type: 'stepModel', dir: -1 }),
        nextModel: () => send({ type: 'stepModel', dir: 1 }),
        prevIR: () => send({ type: 'stepIR', dir: -1 }),
        nextIR: () => send({ type: 'stepIR', dir: 1 }),
        modelType: '', modelTypeStyle: '', modelPos: '', modelTypes: [], hasTypes: false
      };
      const cur = state.models[state.modelIdx];
      if (state.model && cur) {
        const t = typeOf(cur.t);
        v.engine.modelType = '\u00b7 ' + t.label;
        v.engine.modelTypeStyle = 'color: ' + t.color + '; font-weight: 500';
        v.engine.modelPos = '\u00b7 ' + (state.modelIdx + 1) + ' / ' + state.models.length;
        v.engine.modelText = cur.n;
      }
      if (state.models.length > 1) {
        const present = TYPES.filter((t) => state.models.some((m) => (m.t || '') === t.key));
        v.engine.hasTypes = present.length > 1;
        v.engine.modelTypes = present.map((t) => {
          const count = state.models.filter((m) => (m.t || '') === t.key).length;
          const active = cur && (cur.t || '') === t.key;
          return {
            label: t.label + ' ' + count,
            style: 'height: 26px; padding: 0 10px; border-radius: 13px; border: 2px solid #0b0b0c; font-family: \'IBM Plex Mono\', monospace; font-size: 11px; letter-spacing: 0.08em; cursor: pointer; '
              + (active ? 'background: ' + t.color + '; color: #0b0b0c;' : 'background: #15171b; color: ' + t.color + ';'),
            pick: () => send({ type: 'pickModel', index: state.models.findIndex((m) => (m.t || '') === t.key) })
          };
        });
      }
      if (state.ir && state.irs.length && state.irIdx >= 0) {
        v.engine.irText = state.irs[state.irIdx].n + '  \u00b7 ' + (state.irIdx + 1) + ' / ' + state.irs.length;
      }
      if (plugin) {
        v.midi = midiVals(v.accent || '#d9b46a');
        v.audio = audioVals(v.audio);
      }
      if (plugin && Array.isArray(v.slots)) {
        // each amp channel shows the capture loaded on it
        v.slots = v.slots.map((sl, i) => Object.assign({}, sl, { capture: (state.slots || [])[i] ? 'Capture: ' + baseName(state.slots[i]).replace(/\.nam$/i, '') : 'Built-in amp' }));
      }
      {
        // Preset drop-down (drawn by the GUI template) + Load button for preset files
        const comp = this;
        const open = !!(comp.state || {}).presetOpen;
        const closeMenu = () => comp.setState({ presetOpen: false });
        const acc = v.accent || '#d9b46a';
        const item = (name, on, pick) => ({ name, on, mark: on ? '\u2713' : '', pick: () => { closeMenu(); pick(); },
          style: 'padding: 6px 14px; cursor: pointer; white-space: nowrap; overflow: hidden; text-overflow: ellipsis;' + (on ? ' background: #23272c; font-weight: 600' : '') });
        v.preset = {
          name: state.preset, open, caret: open ? '\u25b4' : '\u25be', border: open ? acc : '#4a5158', accent: acc,
          prev: () => stepPreset(-1),
          next: () => stepPreset(1),
          menu: () => { closePopup(); comp.setState({ presetOpen: !open }); },
          close: closeMenu,
          factory: FACTORY.map((f) => item(f.name, f.name === state.preset, () => applyFactory(f))),
          user: state.userPresets.map((n) => item(n, n === state.preset, () => loadPreset({ name: n, factory: false }))),
          noUser: !state.userPresets.length,
          noUserText: plugin ? 'None yet. Click Save to keep your sound.' : 'Saved presets appear here in the plugin.',
          save: (e) => { closeMenu(); saveBox(e); },
          load: () => { closeMenu(); send({ type: 'importPreset' }); }
        };
      }
      if (state.live) {
        const st = this.state || {};
        const opt = st.opt || {};
        const t = tunerFields(state.tunerHz, Number(opt.ref || 440), (opt.mute || 'On') === 'On', v.accent || '#d9b46a');
        v.tuner = Object.assign({}, v.tuner, t);
        v.footerTuner = t.footer;
        // Diagnostics: what the sound engine has switched on, and what the pedals before the amp do to the level
        const NICE = { pitch: 'Pitch', wah: 'Widow', wtrash: 'Trash', comp: 'Comp', drive: 'Drive', boost: 'Boost', phaser: 'Phaser', chorus: 'Chorus', flanger: 'Flanger', doubler: 'Doubler', schorus: 'St.Chorus', delay: 'Delay', reverb: 'Reverb' };
        const onNames = (state.engineOn || '').split(',').filter(Boolean).map((k) => NICE[k] || k);
        const pre = typeof state.preDb === 'number' ? ' \u00b7 pre-amp ' + (state.preDb >= 0 ? '+' : '') + state.preDb.toFixed(1) + ' dB' : '';
        v.footerInfo = 'Engine on: ' + (onNames.length ? onNames.join(', ') : 'none') + pre;
      } else if (plugin) {
        v.footerInfo = 'Not connected to the sound engine yet' + (v.footerInfo ? ' · ' + v.footerInfo : '');
      }
      if (state.live && v.meters) {
        const i = lvl(state.inLvl), o = lvl(state.outLvl);
        v.meters = Object.assign({}, v.meters, { inL: bar(i), inR: bar(i), outL: bar(o), outR: bar(o) });
      }
      return v;
    }
  };

  // Fit the 1100px-wide design to the window, whatever size the plugin window is.
  const fit = () => {
    const app = document.getElementById('app');
    if (app && window.innerWidth > 0) app.style.zoom = String(window.innerWidth / 1100);
  };
  window.addEventListener('resize', fit);
  setTimeout(fit, 0);

  // Right-click menu: window size (like most amp plugins)
  const SIZES = [
    { label: 'Small', scale: 0.8 },
    { label: 'Medium', scale: 1.0 },
    { label: 'Large', scale: 1.18 }
  ];
  let menu = null;
  const closeMenu = () => { if (menu) { menu.remove(); menu = null; } };
  document.addEventListener('contextmenu', (e) => {
    e.preventDefault();
    closeMenu();
    menu = document.createElement('div');
    menu.setAttribute('style', 'position: fixed; z-index: 9999; min-width: 150px; padding: 6px 0; background: #15171b; border: 3px solid #0b0b0c; border-radius: 6px; box-shadow: 4px 4px 0 #0b0b0c; font-family: "IBM Plex Sans", sans-serif; font-size: 13px; color: #e9e2d6');
    const head = document.createElement('div');
    head.textContent = 'WINDOW SIZE';
    head.setAttribute('style', 'padding: 4px 14px 6px; font-family: "IBM Plex Mono", monospace; font-size: 10px; letter-spacing: 0.14em; color: #9aa1a8');
    menu.appendChild(head);
    const current = state.windowScale || window.innerWidth / (1100 * 0.85);
    SIZES.forEach((sz) => {
      const item = document.createElement('div');
      const on = Math.abs(current - sz.scale) < 0.05 || (typeof IPlugSendMsg !== 'function' && sz.scale === 1.0);
      item.textContent = (on ? '\u2713 ' : '\u2003') + sz.label;
      item.setAttribute('style', 'padding: 6px 14px; cursor: pointer');
      item.onmouseenter = () => { item.style.background = '#3d434f'; };
      item.onmouseleave = () => { item.style.background = ''; };
      item.onclick = () => { closeMenu(); state.windowScale = sz.scale; send({ type: 'windowSize', scale: sz.scale }); };
      menu.appendChild(item);
    });
    document.body.appendChild(menu);
    const r = menu.getBoundingClientRect();
    menu.style.left = Math.min(e.clientX, window.innerWidth - r.width - 4) + 'px';
    menu.style.top = Math.min(e.clientY, window.innerHeight - r.height - 4) + 'px';
  });
  document.addEventListener('mousedown', (e) => { if (menu && !menu.contains(e.target)) closeMenu(); });
  document.addEventListener('keydown', (e) => { if (e.key === 'Escape') closeMenu(); });

  const api = { recv, wrap, send, state };
  window.DK = api;
  return api;
})();
