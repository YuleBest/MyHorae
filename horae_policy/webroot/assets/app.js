const $ = id => document.getElementById(id);
const SH = '/data/adb/modules/horae_policy/webroot/horae.sh';
const W  = '/data/adb/horae_policy';

const FACTORY_UP   = [25,27,29,31,33,35,37,39,40,41,43,45,47,49,51,53,55,57,59,61,63];
const FACTORY_DOWN = [23,25,27,29,31,33,35,37,39,40,41,43,45,47,49,51,53,55,57,59,61];
const FACTORY_HAL  = [2, 5, 7, 11, 13, 15, 20];
const HAL_MEANINGS = {
  'NONE':      '无温控限制',
  'LIGHT':     '轻度温控介入',
  'MODERATE':  '中度限频 / 限制后台活性',
  'SEVERE':    '重度限频 / 限制高刷与亮度',
  'CRITICAL':  '极重度保护 / 强制降频与清理',
  'EMERGENCY': '紧急过热保护 / 停用快充与高负载',
  'SHUTDOWN':  '硬件级过热关机保护阈值'
};

let cfg = null;
let factoryCfg = null;
let tele = {};
let dirty = false;
let currentSourceMode = 'current';
let activeFittingZone = 'front';
let userCustomHue = false;

/* ==================== Monet 动态取色算法 (ARGB Hex -> HSL Tonal Spot) ==================== */
function hexToHue(hexStr) {
  let clean = String(hexStr).replace(/^#/, '').trim();
  if (clean.length === 8) clean = clean.slice(2);
  if (clean.length !== 6) return null;
  const r = parseInt(clean.slice(0, 2), 16) / 255;
  const g = parseInt(clean.slice(2, 4), 16) / 255;
  const b = parseInt(clean.slice(4, 6), 16) / 255;
  const max = Math.max(r, g, b), min = Math.min(r, g, b);
  if (max === min) return null;
  let h = 0;
  const d = max - min;
  switch (max) {
    case r: h = (g - b) / d + (g < b ? 6 : 0); break;
    case g: h = (b - r) / d + 2; break;
    case b: h = (r - g) / d + 4; break;
  }
  return Math.round(h * 60);
}

function updateAppearanceControls() {
  let savedTheme = 'auto';
  try {
    const t = localStorage.getItem('horae_theme');
    if (t === 'light' || t === 'dark') savedTheme = t;
  } catch (e) {}
  ['auto', 'light', 'dark'].forEach(m => {
    const btn = $('btnTheme' + m.charAt(0).toUpperCase() + m.slice(1));
    if (btn) btn.classList.toggle('tonal-primary', savedTheme === m);
  });

  const autoBtn = $('btnMonetAuto');
  if (autoBtn) autoBtn.classList.toggle('tonal-primary', !userCustomHue);
  const curHue = parseInt(document.documentElement.style.getPropertyValue('--seed-h') || '216', 10);
  document.querySelectorAll('.swatch[data-hue]').forEach(el => {
    const h = parseInt(el.getAttribute('data-hue'), 10);
    el.classList.toggle('active', userCustomHue && h === curHue);
  });
}

function setMonetHue(h, label, isAuto = false) {
  document.documentElement.style.setProperty('--seed-h', h);
  if (!isAuto) {
    userCustomHue = true;
    try { localStorage.setItem('horae_monet_hue', String(h)); } catch (e) {}
  }
  const lbl = $('monetLabel');
  if (lbl) lbl.textContent = `${label} (${h}°)`;
  updateAppearanceControls();
}

function resetMonetAuto() {
  userCustomHue = false;
  try { localStorage.removeItem('horae_monet_hue'); } catch (e) {}
  const sysHue = tele.monet_seed ? hexToHue(tele.monet_seed) : null;
  const h = sysHue !== null ? sysHue : 216;
  const tag = tele.monet_seed ? `系统壁纸 #${tele.monet_seed.slice(-6)}` : '系统壁纸';
  setMonetHue(h, tag, true);
  toast('已切换为系统壁纸莫奈自动取色');
}

/* ==================== 外观深浅色切换 ==================== */
function applyThemeMode(mode) {
  document.documentElement.setAttribute('data-theme', mode);
}

function setThemePref(pref) {
  try {
    if (pref === 'auto') {
      localStorage.removeItem('horae_theme');
      const isNight = tele.ui_night_mode ? (tele.ui_night_mode === '2') : (window.matchMedia && window.matchMedia('(prefers-color-scheme: dark)').matches);
      applyThemeMode(isNight ? 'dark' : 'light');
      toast('已设为跟随系统深浅色模式');
    } else {
      localStorage.setItem('horae_theme', pref);
      applyThemeMode(pref);
      toast(pref === 'dark' ? '已切换至深色模式' : '已切换至浅色模式');
    }
  } catch (e) {}
  updateAppearanceControls();
}

(function initThemeAndMonet() {
  try {
    const savedTheme = localStorage.getItem('horae_theme');
    if (savedTheme === 'dark' || savedTheme === 'light') {
      applyThemeMode(savedTheme);
    } else if (window.matchMedia && window.matchMedia('(prefers-color-scheme: dark)').matches) {
      applyThemeMode('dark');
    }
    const savedHue = localStorage.getItem('horae_monet_hue');
    if (savedHue !== null && savedHue !== '') {
      const h = parseInt(savedHue, 10);
      if (Number.isFinite(h) && h >= 0 && h <= 360) {
        userCustomHue = true;
        document.documentElement.style.setProperty('--seed-h', h);
        const lbl = $('monetLabel');
        if (lbl) lbl.textContent = `自定义色 (${h}°)`;
      }
    }
  } catch (e) {}
  setTimeout(updateAppearanceControls, 0);
})();

/* ==================== Shell 执行封装 ==================== */
let _cbId = 0;
function runShell(cmd) {
  return new Promise(resolve => {
    const done = (err, stdout, stderr) => {
      if (err) {
        resolve({ ok: false, txt: (stdout || '') + (stderr || '') || ('exit=' + err) });
      } else {
        resolve({ ok: true, txt: stdout || '' });
      }
    };
    try {
      if (window.ksu && typeof window.ksu.exec === 'function') {
        const cbName = '__horae_cb_' + (++_cbId) + '_' + Date.now();
        window[cbName] = (errno, stdout, stderr) => {
          delete window[cbName];
          done(errno, stdout, stderr);
        };
        window.ksu.exec(cmd, '{}', cbName);
      } else if (typeof window.exec === 'function' && window.exec !== runShell) {
        window.exec(cmd, done);
      } else {
        resolve({ ok: false, txt: '未检测到 KernelSU WebUI 执行环境' });
      }
    } catch (e) {
      resolve({ ok: false, txt: 'Exec Exception: ' + e.message });
    }
  });
}

function q(s) { return "'" + String(s).replace(/'/g, "'\\''") + "'"; }
const sh  = (act, args) => runShell('sh ' + SH + ' ' + act + (args ? ' ' + args : ''));
const raw = cmd => runShell(cmd);

function toast(msg, ms = 2400) {
  const t = $('toast');
  t.textContent = msg;
  t.classList.add('show');
  clearTimeout(t._timer);
  t._timer = setTimeout(() => t.classList.remove('show'), ms);
}

function logOut(txt) {
  $('outLog').textContent = txt;
}

/* ==================== HoraeConfig::updateJson 深度合并 ==================== */
function deepMergeHorae(target, source) {
  if (!source || typeof source !== 'object') return target;
  for (const k of Object.keys(source)) {
    const sv = source[k];
    const tv = target[k];
    if (sv && typeof sv === 'object' && !Array.isArray(sv) && tv && typeof tv === 'object' && !Array.isArray(tv)) {
      deepMergeHorae(tv, sv);
    } else {
      target[k] = JSON.parse(JSON.stringify(sv));
    }
  }
  return target;
}

async function buildTrueFactoryConfig() {
  const [rBase, rTarget] = await Promise.all([sh('dump_base'), sh('dump_target')]);
  if (!rBase.ok || !rBase.txt.trim()) throw new Error('读取基础层 horae.conf 失败');
  const baseObj = JSON.parse(rBase.txt);
  if (rTarget.ok && rTarget.txt.trim()) {
    try {
      const targetObj = JSON.parse(rTarget.txt);
      const prj = tele.project || '23101';
      if (targetObj[prj] && typeof targetObj[prj] === 'object') {
        deepMergeHorae(baseObj, targetObj[prj]);
      } else {
        const firstPrj = Object.keys(targetObj).find(k => /^\d+$/.test(k));
        if (firstPrj) deepMergeHorae(baseObj, targetObj[firstPrj]);
      }
    } catch (e) {
      console.warn('合并 target 层警告:', e);
    }
  }
  factoryCfg = JSON.parse(JSON.stringify(baseObj));
  return baseObj;
}

/* ==================== 实时拟合壳温 -> 温控档位状态机 (还原 HoraeThermalStatus::onShellTempChanged) ==================== */
let _lastMatchedLvlIdx = null;
let _teleTimer = null;
let _teleLoading = false;

function computeLiveThermalLevel(resetHyst = false) {
  const tVal = parseFloat(tele.temp_celsius);
  const tm = cfg?.thermal_status_model;
  const up = tm?.temp_threshold || [];
  const dn = tm?.temp_threshold_down || [];
  const st = tm?.thermal_status || [];

  if (isNaN(tVal) || up.length === 0) {
    const rawLv = parseInt(tele.throttling_level, 10);
    return isNaN(rawLv) ? null : rawLv;
  }

  if (resetHyst || _lastMatchedLvlIdx === null || _lastMatchedLvlIdx < 0 || _lastMatchedLvlIdx >= up.length) {
    let idx = 0;
    for (let i = up.length - 1; i >= 1; i--) {
      if (tVal >= up[i]) {
        idx = i;
        break;
      }
    }
    _lastMatchedLvlIdx = idx;
  } else {
    const curIdx = _lastMatchedLvlIdx;
    const nextUp = (curIdx + 1 < up.length) ? up[curIdx + 1] : Infinity;
    const curDn  = (curIdx > 0) ? (dn[curIdx] !== undefined ? dn[curIdx] : (up[curIdx] - 2)) : -Infinity;

    if (tVal >= nextUp) {
      for (let i = up.length - 1; i > curIdx; i--) {
        if (tVal >= up[i]) {
          _lastMatchedLvlIdx = i;
          break;
        }
      }
    } else if (tVal <= curDn) {
      let nextIdx = 0;
      for (let i = curIdx - 1; i >= 1; i--) {
        const d = dn[i] !== undefined ? dn[i] : (up[i] - 2);
        if (tVal > d) {
          nextIdx = i;
          break;
        }
      }
      _lastMatchedLvlIdx = nextIdx;
    }
  }

  return st[_lastMatchedLvlIdx] !== undefined ? st[_lastMatchedLvlIdx] : (_lastMatchedLvlIdx - 1);
}

function updateLiveLevelDom(resetHyst = false) {
  const curLvl = computeLiveThermalLevel(resetHyst);
  const dLevelEl = $('dLevel');
  if (dLevelEl) {
    dLevelEl.textContent = (curLvl !== null && !isNaN(curLvl)) ? ('Lv.' + curLvl) : 'Lv.-';
    dLevelEl.style.color = (curLvl !== null && curLvl >= 7)
      ? 'var(--md-error)'
      : (curLvl !== null && curLvl >= 3)
        ? 'var(--md-warn)'
        : 'var(--md-primary)';
  }

  document.querySelectorAll('.lvl-row[data-row-lvl]').forEach(row => {
    const rowLvl = parseInt(row.getAttribute('data-row-lvl'), 10);
    const isCur = (curLvl !== null && !isNaN(curLvl) && rowLvl === curLvl);
    row.classList.toggle('active-lvl', isCur);
    const pill = row.querySelector('[data-cur-pill]');
    if (pill) {
      pill.style.display = isCur ? 'inline-flex' : 'none';
    }
  });
  return curLvl;
}

/* ==================== 实时遥测刷新 & 莫奈种子色自动同步 ==================== */
async function refreshTelemetry(silent = false) {
  if (_teleLoading) return;
  _teleLoading = true;
  try {
    const r = await sh('status');
    if (!r.ok) {
      $('dSvc').textContent = '异常';
      $('dSvc').style.color = 'var(--md-error)';
      if (!silent) logOut(r.txt);
      return;
    }
    const m = {};
    r.txt.trim().split('\n').forEach(line => {
      const i = line.indexOf('=');
      if (i > 0) m[line.slice(0, i).trim()] = line.slice(i + 1).trim();
    });
    tele = m;

    // 自动提取系统壁纸莫奈取色种子 (如 ff0066ff)
    if (!userCustomHue && m.monet_seed) {
      const sysHue = hexToHue(m.monet_seed);
      if (sysHue !== null) {
        setMonetHue(sysHue, `系统壁纸 (#${m.monet_seed.slice(-6)})`, true);
      }
    }
    // 若用户未手动锁死深浅色，自动同步 Android 系统夜间模式 (ui_night_mode=2 为深色)
    try {
      if (!localStorage.getItem('horae_theme') && m.ui_night_mode) {
        applyThemeMode(m.ui_night_mode === '2' ? 'dark' : 'light');
      }
    } catch (e) {}

    $('dTemp').textContent = (m.temp_celsius && m.temp_celsius !== 'N/A') ? (m.temp_celsius + ' °C') : '-- °C';
    const tVal = parseFloat(m.temp_celsius);
    $('dTemp').style.color = tVal >= 45 ? 'var(--md-error)' : tVal >= 39 ? 'var(--md-warn)' : 'var(--md-primary)';

    const running = m.service === 'running';
    $('dSvc').textContent = running ? '运行中' : (m.service || '已停止');
    $('dSvc').style.color = running ? 'var(--md-primary)' : 'var(--md-warn)';

    updateSourceIndicator();

    $('dMeta').textContent = `${m.model || 'Device'} · ${m.platform || 'SoC'} · Project ${m.project || '--'}`;

    updateLiveLevelDom(false);
    syncFittingOffsetSliderDisplay();
  } finally {
    _teleLoading = false;
  }
}

let thrSourceMode = 'current';
let fitSourceMode = 'current';

function updateSourceIndicator() {
  const isDep = tele.overlay_state === 'deployed';
  const badge = $('dOvlBadge');
  if (badge) {
    badge.textContent = isDep ? '自定义覆盖生效中' : '原厂默认生效中';
    badge.style.backgroundColor = isDep ? 'var(--md-primary-container)' : 'var(--md-surface-container-highest)';
    badge.style.color = isDep ? 'var(--md-on-primary-container)' : 'var(--md-on-surface-variant)';
  }
  const sw = $('horaeEnableSwitch');
  if (sw && !sw.disabled) sw.checked = isDep;
  const tCur = $('thrBtnSrcCurrent');
  const tFac = $('thrBtnSrcFactory');
  if (tCur) {
    tCur.classList.toggle('active', thrSourceMode !== 'factory');
    tCur.classList.toggle('live-on', isDep);
  }
  if (tFac) {
    tFac.classList.toggle('active', thrSourceMode === 'factory');
    tFac.classList.toggle('live-on', !isDep);
  }
  const fCur = $('fitBtnSrcCurrent');
  const fFac = $('fitBtnSrcFactory');
  if (fCur) {
    fCur.classList.toggle('active', fitSourceMode !== 'factory');
    fCur.classList.toggle('live-on', isDep);
  }
  if (fFac) {
    fFac.classList.toggle('active', fitSourceMode === 'factory');
    fFac.classList.toggle('live-on', !isDep);
  }
}

async function toggleHoraeEnable(checked) {
  const sw = $('horaeEnableSwitch');
  if (sw) sw.disabled = true;
  try {
    if (checked) {
      await deployConfig();
    } else {
      const r = await sh('rollback');
      logOut(r.txt);
      dirty = false;
      await refreshTelemetry();
      toast('已关闭自定义温控，已还原原厂配置');
    }
  } finally {
    if (sw) sw.disabled = false;
    updateSourceIndicator();
  }
}

function startTelemetryPolling() {
  if (_teleTimer) clearTimeout(_teleTimer);
  const loop = async () => {
    await refreshTelemetry(true);
    _teleTimer = setTimeout(loop, 2000);
  };
  _teleTimer = setTimeout(loop, 2000);
}

function hasRealFittingModel(obj) {
  const c = obj?.shell_temp_fitting_model?.default?.temp_model?.front?.coefficient;
  return Array.isArray(c) && !(c.length <= 2 && c[0] === 1 && c[1] === 0);
}

/* ==================== 载入配置 ==================== */
async function reloadSectionSource(section, mode) {
  try {
    if (!factoryCfg) await buildTrueFactoryConfig();
    if (!cfg) await reloadSource('current');

    let srcObj = null;
    if (mode === 'factory') {
      srcObj = factoryCfg;
    } else {
      const r = await sh('dump');
      if (!r.ok || !r.txt.trim()) throw new Error(r.txt || 'dump 失败');
      srcObj = JSON.parse(r.txt);
      if (hasRealFittingModel(factoryCfg) && !hasRealFittingModel(srcObj)) {
        srcObj.shell_temp_fitting_model = JSON.parse(JSON.stringify(factoryCfg.shell_temp_fitting_model));
      }
    }

    if (section === 'thresholds') {
      thrSourceMode = mode;
      if (srcObj.thermal_status_model) {
        cfg.thermal_status_model = JSON.parse(JSON.stringify(srcObj.thermal_status_model));
      }
      if (srcObj.thermal_hal_status_trip) {
        cfg.thermal_hal_status_trip = JSON.parse(JSON.stringify(srcObj.thermal_hal_status_trip));
      }
      _lastMatchedLvlIdx = null;
      renderThresholdsTable();
      renderHalAndReport();
      toast(mode === 'factory' ? '温控阈值已载入原厂基准（不影响壳温拟合）' : '温控阈值已切换为当前配置');
    } else if (section === 'fitting') {
      fitSourceMode = mode;
      if (srcObj.shell_temp_fitting_model) {
        cfg.shell_temp_fitting_model = JSON.parse(JSON.stringify(srcObj.shell_temp_fitting_model));
      }
      renderFittingModels();
      toast(mode === 'factory' ? '壳温拟合已载入原厂基准（不影响温控阈值）' : '壳温拟合已切换为当前配置');
    }
    dirty = true;
    validateConfig();
    updateSourceIndicator();
  } catch (e) {
    toast('切换配置源失败: ' + e.message, 3200);
  }
}

async function reloadSource(mode) {
  currentSourceMode = mode;
  thrSourceMode = mode;
  fitSourceMode = mode;
  updateSourceIndicator();
  try {
    if (!factoryCfg) {
      await buildTrueFactoryConfig();
    }
    const isNewPlatform = hasRealFittingModel(factoryCfg) || tele.has_target_conf === '1';

    if (mode === 'factory') {
      cfg = JSON.parse(JSON.stringify(factoryCfg));
      dirty = true;
      toast(isNewPlatform ? '已载入合并 ODM 拟合系数后的原厂基准配置' : '已载入原厂基础配置 (旧平台兼容模式)');
    } else {
      const r = await sh('dump');
      if (!r.ok || !r.txt.trim()) throw new Error(r.txt || 'dump 失败');
      const parsed = JSON.parse(r.txt);
      if (hasRealFittingModel(factoryCfg) && !hasRealFittingModel(parsed)) {
        // 新平台若当前覆盖层缺失拟合模型，优先用原厂 ODM 拟合模型无损修复
        parsed.shell_temp_fitting_model = JSON.parse(JSON.stringify(factoryCfg.shell_temp_fitting_model));
        if (factoryCfg.thermal_hal_status_trip) {
          parsed.thermal_hal_status_trip = JSON.parse(JSON.stringify(factoryCfg.thermal_hal_status_trip));
        }
        if (factoryCfg.ambient_model_version) {
          parsed.ambient_model_version = JSON.parse(JSON.stringify(factoryCfg.ambient_model_version));
        }
        toast('检测到当前配置缺失新平台拟合模型，已自动修复补全');
        dirty = true;
      } else {
        dirty = false;
      }
      cfg = parsed;
      _deployedConstCoeffAvg = getAvgConstCoeff(parsed);
    }
    _lastMatchedLvlIdx = null;
    renderAll();
    updateSourceIndicator();
    logOut(`已载入 [${mode === 'factory' ? '原厂基准配置' : '当前生效配置'}]，平台模式: ${isNewPlatform ? '新平台(ODM合并)' : '旧平台(单配置兼容)'}，JSON 体积: ${JSON.stringify(cfg).length} 字节`);
  } catch (e) {
    toast('载入配置失败: ' + e.message, 3200);
    logOut('载入错误: ' + e.stack);
  }
}

/* ==================== UI 渲染总控 & 传感器 1s 无阻塞自动轮询 ==================== */
let _sensorTimer = null;
let _sensorPollingActive = false;
let _sensorLoading = false;
let _latestZoneMap = {};
let _renderedSensorKeys = '';

function startSensorPolling() {
  stopSensorPolling();
  _sensorPollingActive = true;
  const tick = async () => {
    if (!_sensorPollingActive) return;
    await loadLiveZones(true);
    if (_sensorPollingActive) {
      _sensorTimer = setTimeout(tick, 1000);
    }
  };
  tick();
}

function stopSensorPolling() {
  _sensorPollingActive = false;
  if (_sensorTimer) {
    clearTimeout(_sensorTimer);
    _sensorTimer = null;
  }
}

let _navSuppressClick = false;
let _paneWorkTimer = null;

const _bgTasks = new Map();

function getActivePaneId() {
  const el = document.querySelector('.tab-pane.active');
  return el ? el.id : 'paneThresholds';
}

function syncBgTaskBanner() {
  const banner = $('bgTaskBanner');
  const txt = $('bgTaskText');
  if (!banner || !txt) return;
  if (_bgTasks.size > 0) {
    const firstLabel = _bgTasks.values().next().value;
    txt.textContent = _bgTasks.size > 1 ? `${firstLabel} (+${_bgTasks.size - 1})` : firstLabel;
    banner.classList.add('show');
  } else {
    banner.classList.remove('show');
  }
}

function syncFabState() {
  const paneId = getActivePaneId();
  const meta = PANE_DEPLOY_META[paneId] || PANE_DEPLOY_META.paneThresholds;
  const fab = $('fabDeploy');
  const fabTxt = $('fabText');
  const activeTaskLabel = _bgTasks.get(paneId);

  if (fab) {
    fab.disabled = Boolean(activeTaskLabel);
    const isDirty = (paneId === 'paneCharging')
      ? Boolean(chgIsDirty || _chgSwitchesDirty)
      : (paneId === 'paneOther' ? false : Boolean(dirty));
    fab.classList.toggle('is-dirty', !activeTaskLabel && isDirty);
  }
  if (fabTxt) {
    fabTxt.textContent = activeTaskLabel || `部署${meta.name}`;
  }
  syncBgTaskBanner();
}

function beginBgTask(paneId, label) {
  if (_bgTasks.has(paneId)) return false;
  _bgTasks.set(paneId, label);
  syncFabState();
  return true;
}

function endBgTask(paneId) {
  _bgTasks.delete(paneId);
  syncFabState();
}

function switchPane(paneId, btn, fromDrag) {
  if (_navSuppressClick && !fromDrag) return;
  if (paneId === 'paneFitting' && !isFittingSupported()) {
    toast('当前机型不支持壳温拟合模型');
    if (fromDrag) {
      const curActive = document.querySelector('.md-nav-item.active');
      const pill = $('navPill');
      if (pill && curActive) {
        const idx = Number(curActive.dataset.idx || 0);
        pill.classList.remove('dragging');
        pill.style.transform = `translate3d(${idx * 100}%, 0, 0) scale(1)`;
      }
    }
    return;
  }
  if (_paneWorkTimer) {
    clearTimeout(_paneWorkTimer);
    _paneWorkTimer = null;
  }

  document.querySelectorAll('.tab-pane').forEach(el => el.classList.remove('active'));
  document.querySelectorAll('.md-nav-item').forEach(el => el.classList.remove('active'));
  $(paneId).classList.add('active');
  btn.classList.add('active');

  const statusCard = $('horaeStatusCard');
  if (statusCard) {
    statusCard.style.display = (paneId === 'paneCharging' || paneId === 'paneOther' || paneId === 'paneSystem') ? 'none' : '';
  }
  syncFabState();

  const pill = $('navPill');
  if (pill) {
    const idx = Number(btn.dataset.idx || 0);
    pill.classList.remove('dragging');
    pill.style.transform = `translate3d(${idx * 100}%, 0, 0) scale(1)`;
  }

  window.scrollTo(0, 0);

  if (paneId !== 'paneFitting') stopSensorPolling();
  if (paneId !== 'paneCharging') chgStopPolling();

  const delay = (paneId === 'paneCharging' && chgInited) ? 16 : 60;
  _paneWorkTimer = setTimeout(() => {
    _paneWorkTimer = null;
    if (paneId === 'paneFitting') {
      if (_fittingDirty) {
        _fittingDirty = false;
        renderFittingModels();
      }
      startSensorPolling();
    } else if (paneId === 'paneSystem') {
      syncJsonEditor();
      chgEnsureInit();
      if (chgParsedSections.length > 0) chgSyncRawFromUi(true);
      loadBackups();
      sysRefreshCpulimit();
    } else if (paneId === 'paneCharging') {
      chgEnsureInit();
      chgStartPolling();
      chgMaybeShowFirstTip();
    } else if (paneId === 'paneOther') {
      otherRefreshStatus();
    }
  }, delay);
}

const PANE_DEPLOY_META = {
  paneThresholds: { name: '温控阈值', action: () => deploySection('thresholds') },
  paneFitting:    { name: '壳温拟合', action: () => deploySection('fitting') },
  paneCharging:   { name: '充电控制', action: () => chgSaveAndReload() },
  paneOther:      { name: '其他温控', action: () => otherApplyFpsgo() },
  paneSystem:     { name: '系统设置', action: () => deploySection('system') },
};

function onFabClick() {
  const paneId = getActivePaneId();
  if (_bgTasks.has(paneId)) return;
  const meta = PANE_DEPLOY_META[paneId] || PANE_DEPLOY_META.paneThresholds;
  meta.action();
}

(function initNavDrag() {
  const bar = $('mdNavbar');
  const pill = $('navPill');
  if (!bar || !pill) return;
  const items = Array.from(bar.querySelectorAll('.md-nav-item'));
  let activePtr = null;
  let startX = 0;
  let baseOffset = 0;
  let slotW = 0;
  let isDragging = false;
  let hoverIdx = 0;

  bar.addEventListener('pointerdown', (e) => {
    if (e.button !== undefined && e.button !== 0 && e.pointerType === 'mouse') return;
    activePtr = e.pointerId;
    startX = e.clientX;
    isDragging = false;
    const rect = bar.getBoundingClientRect();
    slotW = (rect.width - 10) / items.length;
    const curIdx = Math.max(0, items.findIndex(el => el.classList.contains('active')));
    baseOffset = curIdx * slotW;
    hoverIdx = curIdx;
    try { bar.setPointerCapture(e.pointerId); } catch (_) {}
  });

  bar.addEventListener('pointermove', (e) => {
    if (activePtr === null || e.pointerId !== activePtr) return;
    const dx = e.clientX - startX;
    if (!isDragging && Math.abs(dx) > 6) {
      isDragging = true;
      pill.classList.add('dragging');
    }
    if (!isDragging) return;
    const maxX = slotW * (items.length - 1);
    const x = Math.max(0, Math.min(maxX, baseOffset + dx));
    pill.style.transform = `translate3d(${x}px, 0, 0) scale(1.08)`;
    const nextIdx = Math.max(0, Math.min(items.length - 1, Math.round(x / slotW)));
    if (nextIdx !== hoverIdx) {
      hoverIdx = nextIdx;
      items.forEach((el, i) => el.classList.toggle('active', i === hoverIdx));
    }
  });

  function finishDrag(e) {
    if (activePtr === null || e.pointerId !== activePtr) return;
    activePtr = null;
    try { bar.releasePointerCapture(e.pointerId); } catch (_) {}
    if (!isDragging) return;
    isDragging = false;
    _navSuppressClick = true;
    setTimeout(() => { _navSuppressClick = false; }, 80);
    const targetBtn = items[hoverIdx];
    if (targetBtn) {
      switchPane(targetBtn.dataset.pane, targetBtn, true);
    }
  }

  bar.addEventListener('pointerup', finishDrag);
  bar.addEventListener('pointercancel', finishDrag);
})();

function isFittingSupported() {
  return hasRealFittingModel(cfg) || hasRealFittingModel(factoryCfg) || tele.has_target_conf === '1';
}

function updateFittingAvailability() {
  const ok = isFittingSupported();
  const navBtn = document.querySelector('.md-nav-item[data-pane="paneFitting"]');
  if (navBtn) {
    navBtn.classList.toggle('nav-disabled', !ok);
    navBtn.setAttribute('aria-disabled', ok ? 'false' : 'true');
  }
  const pane = $('paneFitting');
  if (pane) pane.classList.toggle('fitting-disabled', !ok);
  const sl = $('fittingOffsetSlider');
  if (sl) sl.disabled = !ok;
  if (!ok && pane && pane.classList.contains('active')) {
    const thrBtn = document.querySelector('.md-nav-item[data-pane="paneThresholds"]');
    if (thrBtn) switchPane('paneThresholds', thrBtn);
  }
}

let _fittingDirty = false;

function renderAll() {
  if (!cfg || !cfg.thermal_status_model) return;
  updateFittingAvailability();
  renderThresholdsTable();
  renderHalAndReport();
  if ($('paneFitting').classList.contains('active')) {
    _fittingDirty = false;
    renderFittingModels();
  } else {
    _fittingDirty = true;
  }
  if ($('paneSystem').classList.contains('active')) {
    syncJsonEditor();
  }
  validateConfig();
}

/* ==================== 分区 1: 动态档位表格渲染与增删交互 ==================== */
function getFactoryModel() {
  const fm = factoryCfg?.thermal_status_model;
  return {
    up: Array.isArray(fm?.temp_threshold) && fm.temp_threshold.length >= 2 ? fm.temp_threshold : FACTORY_UP,
    dn: Array.isArray(fm?.temp_threshold_down) && fm.temp_threshold_down.length >= 2 ? fm.temp_threshold_down : FACTORY_DOWN,
    st: Array.isArray(fm?.thermal_status) && fm.thermal_status.length >= 2 ? fm.thermal_status : FACTORY_UP.map((_, i) => i - 1),
    rep: Array.isArray(fm?.thermal_status_report) ? fm.thermal_status_report : [0, 3, 6]
  };
}

function normalizeThermalStatusArray() {
  const tm = cfg?.thermal_status_model;
  if (!tm) return;
  const fm = getFactoryModel();
  const startLvl = (fm.st[0] !== undefined) ? fm.st[0] : -1;
  const n = (tm.temp_threshold || []).length;
  tm.thermal_status = Array.from({ length: n }, (_, idx) => startLvl + idx);
  const validSet = new Set(tm.thermal_status);
  tm.thermal_status_report = (tm.thermal_status_report || [])
    .filter(lvl => validSet.has(lvl))
    .sort((a, b) => a - b);
}

let _modalRowIdx = null;

function ensureHalStatusTrip() {
  if (!cfg.thermal_hal_status_trip) {
    const fh = factoryCfg?.thermal_hal_status_trip;
    cfg.thermal_hal_status_trip = {
      thermal_decs: Array.isArray(fh?.thermal_decs) ? [...fh.thermal_decs] : ['NONE', 'LIGHT', 'MODERATE', 'SEVERE', 'CRITICAL', 'EMERGENCY', 'SHUTDOWN'],
      thermal_status: Array.isArray(fh?.thermal_status) ? [...fh.thermal_status] : [...FACTORY_HAL]
    };
  }
}

function renderThresholdsTable() {
  const tm = cfg.thermal_status_model;
  const up = tm.temp_threshold || [];
  const dn = tm.temp_threshold_down || [];
  const st = tm.thermal_status || [];
  const rep = tm.thermal_status_report || [];
  const curLvl = computeLiveThermalLevel(true);
  const fm = getFactoryModel();

  ensureHalStatusTrip();
  const halSt = cfg.thermal_hal_status_trip.thermal_status || [];
  const halDecs = cfg.thermal_hal_status_trip.thermal_decs || [];

  const firstLv = st.length > 0 ? st[0] : -1;
  const lastLv  = st.length > 0 ? st[st.length - 1] : (up.length - 2);
  const badge = $('lvlCountBadge');
  if (badge) {
    badge.textContent = `共 ${up.length} 档 (Lv.${firstLv}~${lastLv})`;
  }

  const repSum = $('activeReportSummary');
  if (repSum) {
    repSum.textContent = rep.length > 0 ? rep.map(r => 'Lv.' + r).join(', ') : '无 (已关闭全部广播上报)';
  }

  syncOffsetSliderDisplay();

  const rowsHtml = up.map((uVal, i) => {
    const dVal = dn[i] !== undefined ? dn[i] : (uVal - 2);
    const lvl = st[i] !== undefined ? st[i] : (i - 1);
    const isRep = rep.includes(lvl);
    const isCur = curLvl !== null && !isNaN(curLvl) && curLvl === lvl;

    const mappedHals = [];
    halSt.forEach((hLv, hIdx) => {
      if (hLv === lvl && halDecs[hIdx]) mappedHals.push(halDecs[hIdx]);
    });

    const baseU = fm.up[i] !== undefined ? fm.up[i] : uVal;
    const baseD = fm.dn[i] !== undefined ? fm.dn[i] : dVal;
    const diffU = uVal - baseU;
    const diffStr = diffU > 0 ? `+${diffU}°` : diffU < 0 ? `${diffU}°` : '';

    const rowErr = (i > 0 && (uVal <= up[i - 1] || dVal <= dn[i - 1])) || (dVal >= uVal);

    return `
      <div class="lvl-row ${isCur ? 'active-lvl' : ''} ${isRep ? 'report-lvl' : ''} ${rowErr ? 'err-lvl' : ''}" data-row-lvl="${lvl}">
        <div class="lvl-info">
          <div class="lvl-num">
            <span>Lv.${lvl}</span>
            <span class="rep-toggle ${isRep ? 'on' : ''}" onclick="toggleReportLevel(${lvl})" title="点击切换该档位是否向系统广播上报">${isRep ? '上报' : '不报'}</span>
          </div>
          <div class="lvl-tags">
            <span class="tag-pill badge-tonal" data-cur-pill="1" style="display:${isCur ? 'inline-flex' : 'none'}">当前</span>
            ${mappedHals.map(h => `<span class="tag-pill badge-warn" style="cursor:pointer" onclick="openLevelMoreModal(${i})" title="点击查看或修改 HAL 映射">${h}</span>`).join('')}
            ${diffStr ? `<span class="tag-pill badge-tonal">${diffStr}</span>` : ''}
          </div>
        </div>

        <div class="stepper ${uVal !== baseU ? 'changed' : ''}">
          <button class="step-btn" onclick="stepThreshold('up', ${i}, -1)">-</button>
          <input type="number" class="step-in" value="${uVal}" onchange="onThresholdInput('up', ${i}, this.value)">
          <button class="step-btn" onclick="stepThreshold('up', ${i}, 1)">+</button>
        </div>

        <div class="stepper ${dVal !== baseD ? 'changed' : ''}">
          <button class="step-btn" onclick="stepThreshold('down', ${i}, -1)">-</button>
          <input type="number" class="step-in" value="${dVal}" onchange="onThresholdInput('down', ${i}, this.value)">
          <button class="step-btn" onclick="stepThreshold('down', ${i}, 1)">+</button>
        </div>

        <div style="display:flex;justify-content:flex-end">
          <button class="more-dots-btn" onclick="openLevelMoreModal(${i})" title="更多档位与映射设置">
            <svg viewBox="0 0 24 24"><path d="M12 8c1.1 0 2-.9 2-2s-.9-2-2-2-2 .9-2 2 .9 2 2 2zm0 2c-1.1 0-2 .9-2 2s.9 2 2 2 2-.9 2-2-.9-2-2-2zm0 6c-1.1 0-2 .9-2 2s.9 2 2 2 2-.9 2-2-.9-2-2-2z"/></svg>
          </button>
        </div>
      </div>
    `;
  }).join('');

  $('lvlList').innerHTML = rowsHtml;
  updateLiveLevelDom(false);
  if ($('levelMoreModal').classList.contains('open') && _modalRowIdx !== null) {
    renderLevelMoreModal();
  }
}

function openLevelMoreModal(idx) {
  _modalRowIdx = idx;
  renderLevelMoreModal();
  $('levelMoreModal').classList.add('open');
}

function closeLevelMoreModal() {
  $('levelMoreModal').classList.remove('open');
  _modalRowIdx = null;
}

function renderLevelMoreModal() {
  if (!cfg || !cfg.thermal_status_model || _modalRowIdx === null) return;
  const tm = cfg.thermal_status_model;
  const up = tm.temp_threshold || [];
  const dn = tm.temp_threshold_down || [];
  const st = tm.thermal_status || [];
  const rep = tm.thermal_status_report || [];
  if (_modalRowIdx < 0 || _modalRowIdx >= up.length) {
    closeLevelMoreModal();
    return;
  }
  const idx = _modalRowIdx;
  const uVal = up[idx];
  const dVal = dn[idx] !== undefined ? dn[idx] : (uVal - 2);
  const lvl  = st[idx] !== undefined ? st[idx] : (idx - 1);
  const isRep = rep.includes(lvl);
  const curHyst = uVal - dVal;

  $('modalLvlTitle').textContent = `档位 Lv.${lvl} 更多设置`;
  $('modalLvlSub').textContent = `升温触发: ${uVal}°C · 降温回落: ${dVal}°C · 阈值差: ${curHyst}°C`;

  const hystIn = $('modalInHyst');
  if (hystIn) hystIn.value = curHyst;

  const repBtn = $('modalBtnReport');
  if (repBtn) {
    repBtn.textContent = isRep ? '广播上报: 已开启' : '广播上报: 未开启';
    repBtn.classList.toggle('tonal-primary', isRep);
  }

  ensureHalStatusTrip();
  const halDecs = cfg.thermal_hal_status_trip.thermal_decs || [];
  const halSt   = cfg.thermal_hal_status_trip.thermal_status || [];

  $('modalHalList').innerHTML = halDecs.map((hName, hIdx) => {
    const curMappedLvl = halSt[hIdx];
    const mappedIdx = st.indexOf(curMappedLvl);
    const curTempStr = (mappedIdx >= 0 && up[mappedIdx] !== undefined)
      ? `Lv.${curMappedLvl} (${up[mappedIdx]}°C)`
      : `Lv.${curMappedLvl} (末档外)`;
    const isHere = curMappedLvl === lvl;

    return `
      <div class="modal-hal-item ${isHere ? 'mapped-here' : ''}" onclick="assignHalToLevel(${hIdx}, ${lvl})">
        <div>
          <div class="modal-hal-name">
            <span>${hName}</span>
            <span class="tag-pill ${isHere ? 'badge-tonal' : 'badge-warn'}">${isHere ? '当前绑定此档' : '当前: ' + curTempStr}</span>
          </div>
          <div class="modal-hal-desc">${HAL_MEANINGS[hName] || ''}</div>
        </div>
        <span style="font-size:12px;font-weight:700;flex-shrink:0">${isHere ? '取消绑定' : '设为 Lv.' + lvl}</span>
      </div>
    `;
  }).join('');
}

function modalStepLevelHyst(delta) {
  if (_modalRowIdx === null || !cfg || !cfg.thermal_status_model) return;
  const tm = cfg.thermal_status_model;
  const curHyst = (tm.temp_threshold[_modalRowIdx] || 0) - (tm.temp_threshold_down[_modalRowIdx] || 0);
  modalSetLevelHyst(curHyst + delta);
}

function modalSetLevelHyst(rawVal) {
  if (_modalRowIdx === null || !cfg || !cfg.thermal_status_model) return;
  let gap = parseInt(rawVal, 10);
  if (isNaN(gap)) return;
  if (gap < 1) gap = 1;
  if (gap > 15) gap = 15;
  const tm = cfg.thermal_status_model;
  const uVal = tm.temp_threshold[_modalRowIdx];
  tm.temp_threshold_down[_modalRowIdx] = uVal - gap;
  dirty = true;
  renderThresholdsTable();
  validateConfig();
}

function modalInsertBefore() {
  if (_modalRowIdx === null) return;
  if (_modalRowIdx === 0) {
    addLevelAtStart();
  } else {
    insertLevelAfter(_modalRowIdx - 1);
  }
  closeLevelMoreModal();
}

function modalInsertAfter() {
  if (_modalRowIdx === null) return;
  insertLevelAfter(_modalRowIdx);
  closeLevelMoreModal();
}

function modalDeleteCurrent() {
  if (_modalRowIdx === null) return;
  const idx = _modalRowIdx;
  closeLevelMoreModal();
  removeLevelAt(idx);
}

function modalToggleReport() {
  if (_modalRowIdx === null || !cfg || !cfg.thermal_status_model) return;
  const st = cfg.thermal_status_model.thermal_status || [];
  const lvl = st[_modalRowIdx] !== undefined ? st[_modalRowIdx] : (_modalRowIdx - 1);
  toggleReportLevel(lvl);
}

function assignHalToLevel(halIdx, lvl) {
  ensureHalStatusTrip();
  const decs = cfg.thermal_hal_status_trip.thermal_decs || [];
  const hst  = cfg.thermal_hal_status_trip.thermal_status || [];
  const st   = cfg.thermal_status_model.thermal_status || [];
  const up   = cfg.thermal_status_model.temp_threshold || [];
  const lastLv = st.length > 0 ? st[st.length - 1] : 19;
  const hName = decs[halIdx] || ('HAL#' + halIdx);

  if (hst[halIdx] === lvl) {
    hst[halIdx] = lastLv + 1;
    toast(`已将 ${hName} 移至末档之外 (Lv.${lastLv + 1})`);
  } else {
    hst[halIdx] = lvl;
    const lvIdx = st.indexOf(lvl);
    const tStr = (lvIdx >= 0 && up[lvIdx] !== undefined) ? `${up[lvIdx]}°C` : '';
    toast(`已将 ${hName} (${HAL_MEANINGS[hName] || ''}) 映射至 Lv.${lvl} ${tStr}`);
  }
  dirty = true;
  renderThresholdsTable();
  validateConfig();
}

function updateOffsetGuide(guideId, slider, labels) {
  const guide = $(guideId);
  if (!guide || !slider) return;
  const rawPos = parseFloat(slider.value) || 0;
  const maxAbs = Math.max(Math.abs(parseFloat(slider.min) || 0), Math.abs(parseFloat(slider.max) || 1), 1);
  const pct = Math.max(-50, Math.min(50, (rawPos / maxAbs) * 50));
  const relaxDir = guide.dataset.relaxDir === 'left' ? 'left' : 'right';

  let state = 'neutral';
  if (Math.abs(rawPos) >= 0.001) {
    const isRelax = (relaxDir === 'right' && rawPos > 0) || (relaxDir === 'left' && rawPos < 0);
    state = isRelax ? 'relax' : 'cool';
  }
  guide.dataset.state = state;

  const fill = guide.querySelector('.offset-guide-fill');
  if (fill) {
    if (pct > 0) {
      fill.style.left = '50%';
      fill.style.width = `${pct.toFixed(1)}%`;
    } else if (pct < 0) {
      fill.style.left = `${(50 + pct).toFixed(1)}%`;
      fill.style.width = `${(-pct).toFixed(1)}%`;
    } else {
      fill.style.left = '50%';
      fill.style.width = '0%';
    }
  }

  const leftEl = guide.querySelector('.offset-guide-left');
  const rightEl = guide.querySelector('.offset-guide-right');
  if (leftEl) leftEl.classList.toggle('is-active', rawPos < -0.001);
  if (rightEl) rightEl.classList.toggle('is-active', rawPos > 0.001);

  const stateEl = guide.querySelector('.offset-guide-state');
  if (stateEl) {
    if (state === 'relax') stateEl.textContent = labels.relax;
    else if (state === 'cool') stateEl.textContent = labels.cool;
    else stateEl.textContent = labels.neutral || '原厂默认';
  }
}

function syncOffsetSliderDisplay() {
  const slider = $('offsetSlider');
  const lbl = $('offsetValLabel');
  if (!slider || !lbl || !cfg || !cfg.thermal_status_model) return;
  const up = cfg.thermal_status_model.temp_threshold || [];
  const fm = getFactoryModel();
  if (up.length === 0 || fm.up.length === 0) return;

  const cmpLen = Math.min(up.length, fm.up.length);
  let sumDiff = 0;
  let uniform = true;
  const firstDiff = up[0] - fm.up[0];
  for (let i = 0; i < cmpLen; i++) {
    const d = up[i] - fm.up[i];
    sumDiff += d;
    if (d !== firstDiff) uniform = false;
  }
  const avgDiff = Math.round(sumDiff / cmpLen);
  const clamped = Math.max(-10, Math.min(20, avgDiff));
  slider.value = String(clamped <= 0 ? clamped * 2 : clamped);

  const signStr = avgDiff > 0 ? `+${avgDiff}°C` : `${avgDiff}°C`;
  if (uniform && up.length === fm.up.length) {
    lbl.textContent = avgDiff === 0 ? '0°C (原厂默认)' : `${signStr} 偏移`;
  } else {
    lbl.textContent = `约 ${signStr} (含自定义微调)`;
  }
  updateOffsetGuide('offsetGuide', slider, {
    cool: '当前：更凉爽',
    relax: '当前：放宽温控',
    neutral: '原厂默认'
  });
  syncHalOffsetSliderDisplay();
}

function getFactoryHalTrip() {
  const fh = factoryCfg?.thermal_hal_status_trip?.thermal_status;
  return (Array.isArray(fh) && fh.length >= 7) ? fh : FACTORY_HAL;
}

function syncHalOffsetSliderDisplay() {
  const slider = $('halOffsetSlider');
  const lbl = $('halOffsetValLabel');
  const prev = $('halOffsetPreview');
  if (!slider || !lbl || !cfg) return;
  ensureHalStatusTrip();
  const cur = cfg.thermal_hal_status_trip.thermal_status || [];
  const fh = getFactoryHalTrip();
  if (cur.length < 5) return;

  if (prev) prev.textContent = `L${cur[1]}·M${cur[2]}·S${cur[3]}`;

  /* 以 LIGHT / MODERATE / SEVERE (索引 1..3) 相对原厂基准的平均偏移作为滑条回显 */
  let sumDiff = 0;
  let uniform = true;
  const d0 = cur[1] - fh[1];
  for (let i = 1; i <= 3; i++) {
    const d = cur[i] - fh[i];
    sumDiff += d;
    if (d !== d0) uniform = false;
  }
  const avgDiff = Math.round(sumDiff / 3);
  const clamped = Math.max(-3, Math.min(6, avgDiff));
  slider.value = String(clamped <= 0 ? clamped * 2 : clamped);

  const signStr = avgDiff > 0 ? `+${avgDiff}档` : `${avgDiff}档`;
  if (uniform && cur[0] - fh[0] === d0 && cur[4] - fh[4] === d0) {
    lbl.textContent = avgDiff === 0 ? '0档 (默认)' : `${signStr}`;
  } else {
    lbl.textContent = `约 ${signStr}`;
  }
  updateOffsetGuide('halOffsetGuide', slider, {
    cool: '当前：提前上报',
    relax: '当前：延后上报',
    neutral: '原厂默认'
  });
}

function onHalOffsetSliderChange(rawVal) {
  if (!cfg || !cfg.thermal_status_model) return;
  ensureHalStatusTrip();
  const rawPos = parseInt(rawVal, 10) || 0;
  /* 防呆非对称映射：左半 -6..0 映射 -3..0 档，右半 0..+6 映射 0..+6 档 */
  const offset = rawPos <= 0 ? Math.round(rawPos / 2) : rawPos;
  const fh = getFactoryHalTrip();
  const st = cfg.thermal_status_model.thermal_status || [];
  const minLvl = st.length ? Math.min(...st) : 0;
  const maxLvl = st.length ? Math.max(...st) : 20;

  /* 锁定 EMERGENCY(5) 与 SHUTDOWN(6) 不随滑条后移，守住过热关机红线 */
  const lockedEmerg = fh[5] !== undefined ? fh[5] : 15;
  const lockedShut = fh[6] !== undefined ? fh[6] : 20;
  const safeCeil = Math.min(maxLvl, lockedEmerg - 1);

  const next = [...fh];
  for (let i = 0; i <= 4; i++) {
    let v = fh[i] + offset;
    if (v < minLvl) v = minLvl;
    if (v > safeCeil) v = safeCeil;
    if (i > 0 && v < next[i - 1]) v = next[i - 1];
    next[i] = v;
  }
  next[5] = lockedEmerg;
  next[6] = lockedShut;

  cfg.thermal_hal_status_trip.thermal_status = next;
  dirty = true;
  renderThresholdsTable();
  validateConfig();
}

function onOffsetSliderChange(rawOffset, showToast = false) {
  if (!cfg || !cfg.thermal_status_model) return;
  const rawPos = parseInt(rawOffset, 10) || 0;
  const offset = rawPos <= 0 ? Math.round(rawPos / 2) : rawPos;
  const gap = parseInt($('inHystGap').value, 10) || 2;
  const fm = getFactoryModel();
  const tm = cfg.thermal_status_model;
  const curLen = tm.temp_threshold.length || fm.up.length;

  const newUp = [];
  const newDn = [];
  for (let i = 0; i < curLen; i++) {
    const baseU = (i < fm.up.length) ? fm.up[i] : (newUp[i - 1] - offset + 2);
    const baseD = (i < fm.dn.length) ? fm.dn[i] : (baseU - gap);
    const u = baseU + offset;
    const d = $('chkLockHyst').checked ? (u - gap) : (baseD + offset);
    newUp.push(u);
    newDn.push(d);
  }
  tm.temp_threshold = newUp;
  tm.temp_threshold_down = newDn;
  normalizeThermalStatusArray();
  dirty = true;
  renderThresholdsTable();
  validateConfig();
  if (showToast) {
    toast(offset === 0 ? '已归零恢复原厂默认温度基准' : `已设置全局温控偏移 ${offset > 0 ? '+' + offset : offset}°C`);
  }
}

function stepThreshold(which, idx, delta) {
  const tm = cfg.thermal_status_model;
  const arr = which === 'up' ? tm.temp_threshold : tm.temp_threshold_down;
  onThresholdInput(which, idx, (arr[idx] || 0) + delta);
}

function onThresholdInput(which, idx, rawVal) {
  let v = parseInt(rawVal, 10);
  if (isNaN(v)) return;
  if (v < -20) v = -20;
  if (v > 120) v = 120;

  const tm = cfg.thermal_status_model;
  if (which === 'up') {
    tm.temp_threshold[idx] = v;
    if ($('chkLockHyst').checked) {
      const gap = parseInt($('inHystGap').value, 10) || 2;
      tm.temp_threshold_down[idx] = v - gap;
    }
  } else {
    tm.temp_threshold_down[idx] = v;
  }
  dirty = true;
  renderThresholdsTable();
  validateConfig();
}

function addLevelAtStart() {
  if (!cfg || !cfg.thermal_status_model) return;
  const tm = cfg.thermal_status_model;
  const gap = parseInt($('inHystGap').value, 10) || 2;
  const firstUp = tm.temp_threshold[0] !== undefined ? tm.temp_threshold[0] : 25;
  const firstDn = tm.temp_threshold_down[0] !== undefined ? tm.temp_threshold_down[0] : (firstUp - gap);
  const newUp = firstUp - 2;
  const newDn = $('chkLockHyst').checked ? (newUp - gap) : Math.min(newUp - 1, firstDn - 2);

  tm.temp_threshold.unshift(newUp);
  tm.temp_threshold_down.unshift(newDn);
  normalizeThermalStatusArray();
  dirty = true;
  renderThresholdsTable();
  validateConfig();
  toast(`已在首部新增档位 (${newUp}°C / ${newDn}°C)，当前共 ${tm.temp_threshold.length} 档`);
}

function addLevelAtEnd() {
  if (!cfg || !cfg.thermal_status_model) return;
  const tm = cfg.thermal_status_model;
  const gap = parseInt($('inHystGap').value, 10) || 2;
  const len = tm.temp_threshold.length;
  const lastUp = len > 0 ? tm.temp_threshold[len - 1] : 63;
  const lastDn = len > 0 ? tm.temp_threshold_down[len - 1] : (lastUp - gap);
  const newUp = lastUp + 2;
  const newDn = $('chkLockHyst').checked ? (newUp - gap) : Math.min(newUp - 1, lastDn + 2);

  tm.temp_threshold.push(newUp);
  tm.temp_threshold_down.push(newDn);
  normalizeThermalStatusArray();
  dirty = true;
  renderThresholdsTable();
  validateConfig();
  toast(`已在尾部新增档位 (${newUp}°C / ${newDn}°C)，当前共 ${tm.temp_threshold.length} 档`);
}

function insertLevelAfter(idx) {
  if (!cfg || !cfg.thermal_status_model) return;
  const tm = cfg.thermal_status_model;
  const up = tm.temp_threshold;
  const dn = tm.temp_threshold_down;
  if (idx >= up.length - 1) {
    addLevelAtEnd();
    return;
  }
  const gap = parseInt($('inHystGap').value, 10) || 2;
  const curUp = up[idx];
  const nextUp = up[idx + 1];
  const newUp = (nextUp - curUp >= 2) ? Math.floor((curUp + nextUp) / 2) : (curUp + 1);
  const newDn = $('chkLockHyst').checked ? (newUp - gap) : Math.min(newUp - 1, (dn[idx] ?? (curUp - gap)) + 1);

  up.splice(idx + 1, 0, newUp);
  dn.splice(idx + 1, 0, newDn);

  for (let k = idx + 2; k < up.length; k++) {
    if (up[k] <= up[k - 1]) up[k] = up[k - 1] + 1;
    if ($('chkLockHyst').checked) {
      dn[k] = up[k] - gap;
    } else {
      if (dn[k] <= dn[k - 1]) dn[k] = dn[k - 1] + 1;
      if (dn[k] >= up[k]) dn[k] = up[k] - 1;
    }
  }

  normalizeThermalStatusArray();
  dirty = true;
  renderThresholdsTable();
  validateConfig();
  toast(`已在第 ${idx + 1} 档后插入新档位 (${newUp}°C)，当前共 ${up.length} 档`);
}

function removeLevelAt(idx) {
  if (!cfg || !cfg.thermal_status_model) return;
  const tm = cfg.thermal_status_model;
  if (tm.temp_threshold.length <= 2) {
    toast('Horae 温控状态机至少需要保留 2 个档位');
    return;
  }
  const removedUp = tm.temp_threshold[idx];
  tm.temp_threshold.splice(idx, 1);
  tm.temp_threshold_down.splice(idx, 1);
  normalizeThermalStatusArray();
  dirty = true;
  renderThresholdsTable();
  validateConfig();
  toast(`已删除 ${removedUp}°C 档位，当前共 ${tm.temp_threshold.length} 档`);
}

function removeLastLevel() {
  if (!cfg || !cfg.thermal_status_model) return;
  const len = cfg.thermal_status_model.temp_threshold.length;
  removeLevelAt(len - 1);
}

function syncAllHyst() {
  if (!cfg || !cfg.thermal_status_model) return;
  const gap = parseInt($('inHystGap').value, 10) || 2;
  const tm = cfg.thermal_status_model;
  tm.temp_threshold_down = tm.temp_threshold.map(x => x - gap);
  dirty = true;
  renderThresholdsTable();
  validateConfig();
  toast(`已将全部 ${tm.temp_threshold.length} 档降温回落对齐为 UP - ${gap}°C`);
}

function toggleReportLevel(lvl) {
  const tm = cfg.thermal_status_model;
  const rep = new Set(tm.thermal_status_report || []);
  if (rep.has(lvl)) rep.delete(lvl);
  else rep.add(lvl);
  tm.thermal_status_report = Array.from(rep).sort((a, b) => a - b);
  dirty = true;
  renderThresholdsTable();
  validateConfig();
}

function resetReportAndHal() {
  if (!cfg || !cfg.thermal_status_model) return;
  const fm = getFactoryModel();
  const validSet = new Set(cfg.thermal_status_model.thermal_status || []);
  cfg.thermal_status_model.thermal_status_report = fm.rep.filter(lvl => validSet.has(lvl));
  ensureHalStatusTrip();
  const fh = factoryCfg?.thermal_hal_status_trip?.thermal_status;
  cfg.thermal_hal_status_trip.thermal_status = Array.isArray(fh) ? [...fh] : [...FACTORY_HAL];
  _openHalLvl = null;
  dirty = true;
  renderThresholdsTable();
  validateConfig();
  toast('已恢复原厂广播上报节点与 HAL 严重度映射');
}

/* ==================== 全局容错与大数据参数同步 ==================== */
function renderHalAndReport() {
  $('inMaxAbn').value = cfg.max_abn_tz_detect_times !== undefined ? cfg.max_abn_tz_detect_times : 60;
  $('chkBigData').checked = !!(cfg.big_data && cfg.big_data.enable === 1);
}

function onGlobalParamChange() {
  const abn = parseInt($('inMaxAbn').value, 10);
  if (!isNaN(abn) && abn > 0) cfg.max_abn_tz_detect_times = abn;
  if (!cfg.big_data) cfg.big_data = {};
  cfg.big_data.enable = $('chkBigData').checked ? 1 : 0;
  dirty = true;
  validateConfig();
}

/* ==================== 分区 3: 壳温拟合模型精细调校 ==================== */
function renderFittingModels() {
  const models = cfg?.shell_temp_fitting_model?.default?.temp_model;
  if (!models) {
    $('fittingSubtabs').innerHTML = '';
    $('fittingEditor').innerHTML = '<div style="color:var(--md-error)">缺少 shell_temp_fitting_model 数据</div>';
    return;
  }
  const keys = Object.keys(models);
  if (!keys.includes(activeFittingZone)) activeFittingZone = keys[0];

  $('fittingSubtabs').innerHTML = keys.map(k =>
    `<div class="seg-item ${k === activeFittingZone ? 'active' : ''}" onclick="selectFittingZone('${k}')">${k}</div>`
  ).join('');

  const m = models[activeFittingZone];
  const zones = m.thermal_zone || [];
  const hasC1 = Array.isArray(m.coefficient_1);
  const hasC2 = Array.isArray(m.coefficient_2);
  const hasC3 = Array.isArray(m.coefficient_3);

  let html = `
    <div class="ctrl-row" style="border-top:none;padding-top:2px">
      <span>部位参数 (index: ${m.index}, type: ${m.type})</span>
      <span class="badge-tonal">${zones.length} 路传感器</span>
    </div>
  `;

  if (m.const_coeff !== undefined) {
    const eqDeg = (m.const_coeff / 1000).toFixed(2);
    html += `
      <div class="ctrl-row">
        <span>常数偏置 <b>const_coeff</b> (≈ ${eqDeg}°C)</span>
        <div style="display:flex;align-items:center;gap:6px">
          <button class="sm" onclick="adjustZoneConst('${activeFittingZone}', -500)">-0.5°C</button>
          <input type="number" step="0.1" class="num-input" style="width:76px" value="${m.const_coeff}" onchange="setZoneConst('${activeFittingZone}', this.value)">
          <button class="sm" onclick="adjustZoneConst('${activeFittingZone}', 500)">+0.5°C</button>
        </div>
      </div>
    `;
  }

  if (m.bat_bias !== undefined) {
    html += `
      <div class="ctrl-row">
        <span>电池温差偏置 <b>bat_bias</b> (m°C)</span>
        <input type="number" class="num-input" style="width:76px" value="${m.bat_bias}" onchange="setZoneBatBias('${activeFittingZone}', this.value)">
      </div>
    `;
  }

  html += zones.map((zName, idx) => {
    const liveVal = _latestZoneMap[zName];
    return `
      <div class="tz-card">
        <div class="tz-card-hdr">
          <span class="tz-card-name">${idx + 1}. ${zName}</span>
          <span class="tz-card-live" data-tz-live="${zName}">${liveVal ? '实时 ' + liveVal : ''}</span>
        </div>
        <div class="tz-coeff-grid">
          <div class="tz-coeff-cell">
            <span class="tz-coeff-lbl">主权重 coeff</span>
            <input type="number" step="0.0001" class="coeff-in" value="${m.coefficient?.[idx] ?? 0}" onchange="setZoneCoeff('${activeFittingZone}', 'coefficient', ${idx}, this.value)">
          </div>
          ${hasC1 ? `
          <div class="tz-coeff-cell">
            <span class="tz-coeff-lbl">coeff_1</span>
            <input type="number" step="0.0001" class="coeff-in" value="${m.coefficient_1?.[idx] ?? 0}" onchange="setZoneCoeff('${activeFittingZone}', 'coefficient_1', ${idx}, this.value)">
          </div>` : ''}
          ${hasC2 ? `
          <div class="tz-coeff-cell">
            <span class="tz-coeff-lbl">coeff_2</span>
            <input type="number" step="0.0001" class="coeff-in" value="${m.coefficient_2?.[idx] ?? 0}" onchange="setZoneCoeff('${activeFittingZone}', 'coefficient_2', ${idx}, this.value)">
          </div>` : ''}
          ${hasC3 ? `
          <div class="tz-coeff-cell">
            <span class="tz-coeff-lbl">coeff_3</span>
            <input type="number" step="0.0001" class="coeff-in" value="${m.coefficient_3?.[idx] ?? 0}" onchange="setZoneCoeff('${activeFittingZone}', 'coefficient_3', ${idx}, this.value)">
          </div>` : ''}
        </div>
      </div>
    `;
  }).join('');

  $('fittingEditor').innerHTML = html;
  syncFittingOffsetSliderDisplay();
}

function toggleNtcZones() {
  const body = $('ntcZonesBody');
  const badge = $('ntcCollapseBadge');
  if (!body || !badge) return;
  const open = body.style.display === 'none';
  body.style.display = open ? 'block' : 'none';
  badge.textContent = open ? '收起 ▴' : '展开 ▾';
}

let _deployedConstCoeffAvg = null;

function getAvgConstCoeff(modelObj) {
  const tm = modelObj?.shell_temp_fitting_model?.default?.temp_model;
  if (!tm) return null;
  const vals = Object.values(tm)
    .map(m => m?.const_coeff)
    .filter(v => typeof v === 'number' && !isNaN(v));
  if (vals.length === 0) return null;
  return vals.reduce((a, b) => a + b, 0) / vals.length;
}

function syncFittingOffsetSliderDisplay() {
  const slider = $('fittingOffsetSlider');
  const lbl = $('fittingOffsetValLabel');
  const previewEl = $('fittingPreviewTemp');
  const models = cfg?.shell_temp_fitting_model?.default?.temp_model;
  const baseModels = factoryCfg?.shell_temp_fitting_model?.default?.temp_model;
  if (!slider || !lbl || !models || !baseModels) return;

  const diffs = [];
  Object.keys(models).forEach(k => {
    const m = models[k];
    const bm = baseModels[k];
    if (m && bm && typeof m.const_coeff === 'number' && typeof bm.const_coeff === 'number') {
      diffs.push((m.const_coeff - bm.const_coeff) / 1000);
    }
  });
  if (diffs.length === 0) return;

  const sum = diffs.reduce((a, b) => a + b, 0);
  const avgDiff = Math.round((sum / diffs.length) * 2) / 2;
  const uniform = diffs.every(d => Math.abs(d - diffs[0]) < 0.05);
  const clamped = Math.max(-20, Math.min(10, avgDiff));
  slider.value = String(clamped <= 0 ? clamped : Math.round(clamped * 2));

  const valText = Number.isInteger(avgDiff) ? String(avgDiff) : avgDiff.toFixed(1);
  const signStr = avgDiff > 0 ? `+${valText}°C` : `${valText}°C`;
  if (uniform && Math.abs(avgDiff) < 0.05) {
    lbl.textContent = '0°C (原厂默认)';
  } else if (uniform) {
    lbl.textContent = `${signStr} 偏移`;
  } else {
    lbl.textContent = `约 ${signStr} (含自定义微调)`;
  }
  updateOffsetGuide('fittingOffsetGuide', slider, {
    cool: '当前：抬高壳温',
    relax: '当前：压低壳温',
    neutral: '原厂默认'
  });

  if (previewEl) {
    const liveT = parseFloat(tele.temp_celsius);
    const curAvg = getAvgConstCoeff(cfg);
    const depAvg = (_deployedConstCoeffAvg !== null) ? _deployedConstCoeffAvg : getAvgConstCoeff(factoryCfg);
    if (!isNaN(liveT) && curAvg !== null && depAvg !== null) {
      const est = liveT + (curAvg - depAvg) / 1000;
      previewEl.textContent = `预计壳温 ${est.toFixed(1)} °C`;
      previewEl.style.color = est >= 45 ? 'var(--md-error)' : est >= 39 ? 'var(--md-warn)' : 'var(--md-primary)';
    } else {
      previewEl.textContent = '预计壳温 -- °C';
    }
  }
}

function onFittingOffsetSliderChange(rawOffset) {
  const models = cfg?.shell_temp_fitting_model?.default?.temp_model;
  const baseModels = factoryCfg?.shell_temp_fitting_model?.default?.temp_model;
  if (!models) return;
  const rawPos = parseFloat(rawOffset) || 0;
  const offsetDeg = rawPos <= 0 ? rawPos : Math.round((rawPos / 2) * 2) / 2;
  Object.keys(models).forEach(k => {
    const m = models[k];
    if (m && typeof m.const_coeff === 'number') {
      const baseConst = (baseModels && baseModels[k] && typeof baseModels[k].const_coeff === 'number')
        ? baseModels[k].const_coeff
        : m.const_coeff;
      m.const_coeff = Math.round(baseConst + offsetDeg * 1000);
    }
  });
  dirty = true;
  renderFittingModels();
  validateConfig();
}

function selectFittingZone(z) {
  activeFittingZone = z;
  renderFittingModels();
}

function adjustZoneConst(zone, delta) {
  const m = cfg.shell_temp_fitting_model.default.temp_model[zone];
  if (m && typeof m.const_coeff === 'number') {
    m.const_coeff = Math.round((m.const_coeff + delta) * 10) / 10;
    dirty = true;
    renderFittingModels();
    validateConfig();
  }
}

function setZoneConst(zone, val) {
  const v = parseFloat(val);
  if (isNaN(v)) return;
  cfg.shell_temp_fitting_model.default.temp_model[zone].const_coeff = v;
  dirty = true;
  renderFittingModels();
  validateConfig();
}

function setZoneBatBias(zone, val) {
  const v = parseInt(val, 10);
  if (isNaN(v)) return;
  cfg.shell_temp_fitting_model.default.temp_model[zone].bat_bias = v;
  dirty = true;
  validateConfig();
}

function setZoneCoeff(zone, arrKey, idx, val) {
  const v = parseFloat(val);
  if (isNaN(v)) return;
  cfg.shell_temp_fitting_model.default.temp_model[zone][arrKey][idx] = v;
  dirty = true;
  validateConfig();
}

async function loadLiveZones(silent = false) {
  if (_sensorLoading) return;
  _sensorLoading = true;
  const box = $('liveZonesBox');
  if (!silent && !Object.keys(_latestZoneMap).length) {
    box.innerHTML = '<span style="color:var(--md-on-surface-variant);font-size:12px">读取中...</span>';
  }
  try {
    const r = await sh('zones');
    if (!r.ok || !r.txt.trim()) {
      if (!silent) box.innerHTML = '<span style="color:var(--md-error)">读取失败</span>';
      return;
    }
    const interested = new Set(['ap_ntc', 'battery', 'ltepa_ntc', 'nrpa_ntc', 'master_cp_temp', 'quiet-pa-ntc', 'quiet-rf-bottom-ntc', 'soc_max', 'gpu_max']);
    const items = [];
    const zMap = {};
    r.txt.trim().split('\n').forEach(line => {
      const idx = line.indexOf('=');
      if (idx <= 0) return;
      const k = line.slice(0, idx).trim();
      const v = line.slice(idx + 1).trim();
      const num = parseInt(v, 10);
      if (!isNaN(num) && num <= -30000) return;
      const deg = !isNaN(num) ? (Math.abs(num) > 200 ? (num / 1000).toFixed(1) + '°C' : num + '°C') : v;
      zMap[k] = deg;
      if (interested.has(k) || k.includes('ntc') || k.includes('temp') || k.includes('therm')) {
        items.push({ k, deg, priority: interested.has(k) ? 0 : 1 });
      }
    });
    _latestZoneMap = zMap;
    items.sort((a, b) => a.priority - b.priority || a.k.localeCompare(b.k));
    const topItems = items.slice(0, 16);
    const keySig = topItems.map(it => it.k).join('|');

    const escAttr = s => String(s).replace(/&/g, '&amp;').replace(/"/g, '&quot;').replace(/</g, '&lt;').replace(/>/g, '&gt;');
    if (keySig !== _renderedSensorKeys || !box.querySelector('[data-sensor-val]')) {
      _renderedSensorKeys = keySig;
      box.innerHTML = topItems.map(it => {
        const ek = escAttr(it.k);
        return `<div class="sensor-item"><span class="sensor-name" title="${ek}">${ek}</span><b class="sensor-val" data-sensor-val="${ek}">${escAttr(it.deg)}</b></div>`;
      }).join('') || '<span>未找到匹配的传感器</span>';
    } else {
      const valEls = box.querySelectorAll('[data-sensor-val]');
      const elMap = {};
      valEls.forEach(el => { elMap[el.getAttribute('data-sensor-val')] = el; });
      topItems.forEach(it => {
        const el = elMap[it.k];
        if (el && el.textContent !== it.deg) el.textContent = it.deg;
      });
    }

    document.querySelectorAll('[data-tz-live]').forEach(el => {
      const zName = el.getAttribute('data-tz-live');
      const nextTxt = zMap[zName] ? ('实时 ' + zMap[zName]) : '';
      if (el.textContent !== nextTxt) el.textContent = nextTxt;
    });
  } finally {
    _sensorLoading = false;
  }
}

/* ==================== 安全校验引擎 ==================== */
function validateConfig() {
  const pill = $('validationStatus');
  syncFabState();

  if (!cfg || !cfg.thermal_status_model) {
    pill.textContent = '配置未加载';
    pill.style.color = 'var(--md-error)';
    return false;
  }
  const tm = cfg.thermal_status_model;
  const up = tm.temp_threshold || [];
  const dn = tm.temp_threshold_down || [];
  const st = tm.thermal_status || [];
  const errs = [];

  if (up.length < 2) {
    errs.push(`温控档位数量至少需 2 档 (当前 ${up.length} 档)`);
  }
  if (up.length !== dn.length || up.length !== st.length) {
    errs.push(`阈值与状态数组长度不一致 (UP:${up.length} / DN:${dn.length} / ST:${st.length})`);
  }
  for (let i = 1; i < up.length; i++) {
    const lvName = st[i] !== undefined ? st[i] : (i - 1);
    if (up[i] <= up[i - 1]) {
      errs.push(`Lv.${lvName} 升温值 (${up[i]}°C) 需大于前一档 (${up[i - 1]}°C)`);
      break;
    }
  }
  for (let i = 1; i < dn.length; i++) {
    const lvName = st[i] !== undefined ? st[i] : (i - 1);
    if (dn[i] <= dn[i - 1]) {
      errs.push(`Lv.${lvName} 降温值 (${dn[i]}°C) 需大于前一档 (${dn[i - 1]}°C)`);
      break;
    }
  }
  for (let i = 0; i < up.length; i++) {
    const lvName = st[i] !== undefined ? st[i] : (i - 1);
    if (dn[i] >= up[i]) {
      errs.push(`Lv.${lvName} 降温值 (${dn[i]}°C) 需小于升温值 (${up[i]}°C)`);
      break;
    }
  }

  const isNewPlatform = hasRealFittingModel(factoryCfg) || tele.has_target_conf === '1';
  if (isNewPlatform && !hasRealFittingModel(cfg)) {
    errs.push('机型壳温拟合模型缺失，请点击 [载入原厂]');
  }

  if (errs.length > 0) {
    pill.textContent = errs[0];
    pill.style.color = 'var(--md-error)';
    return false;
  }

  const modeTag = isNewPlatform ? `${up.length} 档` : `${up.length} 档 · 旧平台兼容`;
  pill.textContent = dirty ? `校验通过 (${modeTag}) · 有未部署的修改` : `校验通过 (${modeTag}) · 策略已同步`;
  pill.style.color = dirty ? 'var(--md-warn)' : 'var(--md-primary)';
  return true;
}

/* ==================== 部署、回滚、服务与备份管理 ==================== */
async function deploySection(scope) {
  if (!validateConfig()) {
    toast('配置校验未通过，请先修正异常项', 3200);
    return;
  }
  const scopePanes = { thresholds: 'paneThresholds', fitting: 'paneFitting', system: 'paneSystem' };
  const scopeLabels = { thresholds: '温控阈值', fitting: '壳温拟合', system: '系统设置' };
  const paneId = scopePanes[scope] || getActivePaneId();
  const label = scopeLabels[scope] || '策略';
  if (!beginBgTask(paneId, `部署${label}中...`)) return;

  try {
    if (!factoryCfg) await buildTrueFactoryConfig();
    let baseCfg = null;
    try {
      const r = await sh('dump');
      if (r.ok && r.txt.trim()) baseCfg = JSON.parse(r.txt);
    } catch (_) {}
    if (!baseCfg) baseCfg = JSON.parse(JSON.stringify(factoryCfg));
    if (hasRealFittingModel(factoryCfg) && !hasRealFittingModel(baseCfg)) {
      baseCfg.shell_temp_fitting_model = JSON.parse(JSON.stringify(factoryCfg.shell_temp_fitting_model));
      if (factoryCfg.thermal_hal_status_trip && !baseCfg.thermal_hal_status_trip) {
        baseCfg.thermal_hal_status_trip = JSON.parse(JSON.stringify(factoryCfg.thermal_hal_status_trip));
      }
      if (factoryCfg.ambient_model_version && !baseCfg.ambient_model_version) {
        baseCfg.ambient_model_version = JSON.parse(JSON.stringify(factoryCfg.ambient_model_version));
      }
    }

    if (scope === 'thresholds') {
      baseCfg.thermal_status_model = JSON.parse(JSON.stringify(cfg.thermal_status_model));
      if (cfg.thermal_hal_status_trip) {
        baseCfg.thermal_hal_status_trip = JSON.parse(JSON.stringify(cfg.thermal_hal_status_trip));
      }
      thrSourceMode = 'current';
    } else if (scope === 'fitting') {
      baseCfg.shell_temp_fitting_model = JSON.parse(JSON.stringify(cfg.shell_temp_fitting_model));
      fitSourceMode = 'current';
      _deployedConstCoeffAvg = getAvgConstCoeff(cfg);
    } else if (scope === 'system') {
      if (cfg.max_abn_tz_detect_times !== undefined) {
        baseCfg.max_abn_tz_detect_times = cfg.max_abn_tz_detect_times;
      }
      if (cfg.big_data !== undefined) {
        baseCfg.big_data = JSON.parse(JSON.stringify(cfg.big_data));
      }
    }

    const jsonStr = JSON.stringify(baseCfg);
    const b64 = btoa(unescape(encodeURIComponent(jsonStr)));

    const wRes = await raw('echo ' + q(b64) + ' | base64 -d > ' + W + '/pending.json && echo WRITE_OK');
    if (!wRes.ok || !wRes.txt.includes('WRITE_OK')) {
      toast('写入临时配置失败');
      logOut(wRes.txt);
      return;
    }
    const aRes = await sh('apply', W + '/pending.json');
    logOut(aRes.txt);
    if (!aRes.ok || aRes.txt.includes('ERROR:')) {
      toast('部署失败，请检查终端日志', 3400);
      return;
    }
    try { localStorage.setItem('horae_last_saved_json', jsonStr); } catch (e) {}
    dirty = false;
    updateSourceIndicator();
    validateConfig();
    await refreshTelemetry();
    toast(`${label}已部署并热重载生效`);
  } catch (e) {
    toast(`${label}部署异常: ` + (e?.message || e), 3200);
  } finally {
    endBgTask(paneId);
  }
}

async function deployConfig() {
  if (!validateConfig()) {
    toast('配置校验未通过，请先修正异常项', 3200);
    return;
  }
  const jsonStr = JSON.stringify(cfg);
  const b64 = btoa(unescape(encodeURIComponent(jsonStr)));

  toast('正在加密并写入 /data/oplus_lib/horae.conf...');
  const wRes = await raw('echo ' + q(b64) + ' | base64 -d > ' + W + '/pending.json && echo WRITE_OK');
  if (!wRes.ok || !wRes.txt.includes('WRITE_OK')) {
    toast('写入临时配置失败');
    logOut(wRes.txt);
    return;
  }

  const aRes = await sh('apply', W + '/pending.json');
  logOut(aRes.txt);
  if (!aRes.ok || aRes.txt.includes('ERROR:')) {
    toast('部署失败，请检查终端日志', 3400);
    return;
  }

  try {
    localStorage.setItem('horae_last_saved_json', jsonStr);
  } catch (e) {}

  dirty = false;
  toast('部署成功，新温控策略已生效', 2800);
  await refreshTelemetry();
  await reloadSource('current');
}

let _lastSavedCandidate = null;

function buildConfigFingerprint(c) {
  if (!c || typeof c !== 'object') return '';
  return JSON.stringify({
    tm: c.thermal_status_model || null,
    hal: c.thermal_hal_status_trip || null,
    fit: c.shell_temp_fitting_model?.default?.temp_model || null,
    abn: c.max_abn_tz_detect_times ?? 60,
    bd: c.big_data?.enable ?? 1
  });
}

function summarizeConfigBrief(c) {
  const up = c?.thermal_status_model?.temp_threshold || [];
  const rep = c?.thermal_status_model?.thermal_status_report || [];
  const hal = c?.thermal_hal_status_trip?.thermal_status || [];
  const fc  = c?.shell_temp_fitting_model?.default?.temp_model?.front?.const_coeff;
  const rangeStr = up.length > 0 ? `${up.length} 档 (${up[0]}°C ~ ${up[up.length - 1]}°C)` : '未知';
  const repStr = rep.length > 0 ? rep.map(r => 'Lv.' + r).join(',') : '无';
  const halStr = hal.length > 0 ? hal.join(',') : '默认';
  const fcStr = fc !== undefined ? `${fc} (${(fc / 1000).toFixed(2)}°C)` : '-';
  return `档位: <b>${rangeStr}</b><br>上报: <b>${repStr}</b> · HAL: <b>[${halStr}]</b><br>front偏置: <b>${fcStr}</b>`;
}

async function checkSavedConfigDiff() {
  if (!cfg) return;
  let savedStr = '';
  try {
    const r = await sh('dump_saved');
    if (r.ok && r.txt && r.txt.trim().startsWith('{')) {
      savedStr = r.txt.trim();
    }
  } catch (e) {}
  if (!savedStr) {
    try {
      savedStr = localStorage.getItem('horae_last_saved_json') || '';
    } catch (e) {}
  }
  if (!savedStr || !savedStr.startsWith('{')) return;

  try {
    const savedObj = JSON.parse(savedStr);
    if (!savedObj || !savedObj.thermal_status_model) return;
    const curFp = buildConfigFingerprint(cfg);
    const savFp = buildConfigFingerprint(savedObj);
    if (curFp !== savFp) {
      _lastSavedCandidate = savedObj;
      $('syncDiffDetail').innerHTML = `
        <div style="margin-bottom:8px;padding-bottom:8px;border-bottom:1px solid var(--md-outline-variant)">
          <div style="color:var(--md-warn);font-weight:700;margin-bottom:2px">系统当前生效配置：</div>
          ${summarizeConfigBrief(cfg)}
        </div>
        <div>
          <div style="color:var(--md-primary);font-weight:700;margin-bottom:2px">上次保存的配置：</div>
          ${summarizeConfigBrief(savedObj)}
        </div>
      `;
      $('syncSavedModal').classList.add('open');
    }
  } catch (e) {
    console.warn('比对上次保存配置失败:', e);
  }
}

function closeSyncSavedModal() {
  $('syncSavedModal').classList.remove('open');
}

async function syncToLastSaved(deployNow) {
  if (!_lastSavedCandidate) {
    closeSyncSavedModal();
    return;
  }
  cfg = JSON.parse(JSON.stringify(_lastSavedCandidate));
  dirty = true;
  renderAll();
  closeSyncSavedModal();
  if (deployNow) {
    await deployConfig();
  } else {
    toast('已将上次保存的配置载入界面，点击右下角即可部署');
  }
}

async function hotReload() {
  const r = await sh('reload');
  logOut(r.txt);
  toast('已触发在线配置热重载');
  await refreshTelemetry();
}

async function rollbackFactory() {
  if (!confirm('确认删除 /data/oplus_lib/horae.conf 覆盖层并恢复系统默认温控？')) return;
  const r = await sh('rollback');
  logOut(r.txt);
  toast('已删除覆盖层并恢复原厂温控');
  dirty = false;
  await refreshTelemetry();
  await reloadSource('current');
}

async function ctrlService(act, val) {
  const r = await sh('service', act + (val !== undefined ? ' ' + val : ''));
  logOut(r.txt);
  toast(`已执行服务操作: ${act}`);
  await refreshTelemetry();
}

async function createGlobalBackup() {
  const r = await sh('backup_global');
  logOut(r.txt);
  if (!r.ok || r.txt.includes('ERROR:')) {
    toast('创建全局备份失败');
    return;
  }
  toast('已创建全局备份快照');
  await loadBackups();
}

async function deleteBackup(name) {
  if (!confirm(`确认删除备份 [${name}]？`)) return;
  const r = await sh('del_backup', name);
  logOut(r.txt);
  toast('已删除备份: ' + name);
  await loadBackups();
}

async function loadBackups() {
  const r = await sh('backups');
  const box = $('backupList');
  if (!r.ok || !r.txt.trim()) {
    box.innerHTML = '暂无备份记录';
    return;
  }
  const escH = s => String(s || '').replace(/&/g, '&amp;').replace(/"/g, '&quot;').replace(/'/g, '&#39;').replace(/</g, '&lt;').replace(/>/g, '&gt;');
  const lines = r.txt.trim().split('\n').filter(Boolean);
  box.innerHTML = lines.map(l => {
    const [name, size, time, tags] = l.split('|');
    const en = escH(name);
    const tagBadge = tags ? `<span class="badge-tonal" style="font-size:10px;padding:1px 6px;margin-left:4px">${escH(tags)}</span>` : '';
    return `
      <div class="ctrl-row">
        <div style="min-width:0">
          <div style="font-weight:600;color:var(--md-on-surface);display:flex;align-items:center;flex-wrap:wrap">${en}${tagBadge}</div>
          <div style="font-size:11px;color:var(--md-on-surface-variant)">${escH(time)} · ${escH(size)} B</div>
        </div>
        <div style="display:flex;gap:6px;flex-shrink:0">
          <button class="sm" data-bact="restore" data-bname="${en}">恢复</button>
          <button class="sm error-tonal" data-bact="delete" data-bname="${en}">删除</button>
        </div>
      </div>
    `;
  }).join('');
  box.querySelectorAll('button[data-bact]').forEach(btn => {
    btn.onclick = () => {
      const n = btn.getAttribute('data-bname') || '';
      if (btn.getAttribute('data-bact') === 'restore') restoreBackup(n);
      else deleteBackup(n);
    };
  });
}

async function restoreBackup(name) {
  if (!confirm(`确认恢复全局备份 [${name}]？`)) return;
  const r = await sh('restore', name);
  logOut(r.txt);
  toast('已恢复备份: ' + name);
  await refreshTelemetry();
  await reloadSource('current');
  if (chgInited) {
    await chgLoadFile(chgCurrentFile, 'current');
    await chgRefreshStatus();
  }
  try {
    if (cfg) localStorage.setItem('horae_last_saved_json', JSON.stringify(cfg));
  } catch (e) {}
}

function syncJsonEditor() {
  if (!cfg) return;
  $('rawJsonArea').value = JSON.stringify(cfg, null, 2);
}

function applyJsonEditorToUi() {
  try {
    const parsed = JSON.parse($('rawJsonArea').value);
    cfg = parsed;
    dirty = true;
    renderAll();
    toast('已将 JSON 内容应用至界面');
  } catch (e) {
    toast('JSON 语法错误: ' + e.message, 3200);
  }
}

async function runSelftest() {
  const r = await sh('selftest');
  logOut(r.txt);
  toast(r.txt.includes('PASS') ? 'FIPS-197 AES-128-CBC 自检通过' : '自检失败');
}

async function runDiagCollect() {
  const btn = $('btnDiagCollect');
  if (btn) { btn.disabled = true; btn.textContent = '诊断采集中...'; }
  try {
    let out = '';
    try {
      out = await chgKsuExec(`sh "${CHG_CTL}" diag`);
    } catch (e) {
      out = (e && e.message) ? e.message : String(e);
    }
    logOut(out || '诊断完成');
    const m = out.match(/日志文件已生成:\s*(.+)/);
    if (m && m[1]) {
      toast('诊断日志已导出: ' + m[1].trim(), 4200);
    } else {
      toast('诊断已执行，请查看下方输出', 3200);
    }
  } finally {
    if (btn) { btn.disabled = false; btn.textContent = '一键诊断并导出 .log'; }
  }
}

/* ==================== 初始化 ==================== */
function preloadSecondaryPanes() {
  const run = () => {
    try { chgEnsureInit(); } catch (_) {}
    try { if (typeof otherRefreshStatus === 'function') otherRefreshStatus(); } catch (_) {}
    try { if (typeof sysRefreshCpulimit === 'function') sysRefreshCpulimit(); } catch (_) {}
    try { if (typeof loadBackups === 'function') loadBackups(); } catch (_) {}
  };
  if (typeof requestIdleCallback === 'function') {
    requestIdleCallback(run, { timeout: 600 });
  } else {
    setTimeout(run, 120);
  }
}

(async function init() {
  await Promise.all([refreshTelemetry(), reloadSource('current')]);
  startTelemetryPolling();
  setTimeout(() => { checkSavedConfigDiff(); }, 0);
  preloadSecondaryPanes();
})();

/* ==================== 充电温控曲线 (FastChg Ptrace Hook) ==================== */
const CHG_CTL = '/data/adb/modules/horae_policy/webroot/chg_ctl.sh';
const CHG_PROTO_ORDER = ['SVOOC', 'PPS', 'UFCS', 'VOOC', 'PD', 'QC', 'DCP', 'SDP', 'CDP'];
const CHG_PROTO_NAMES = {
  SVOOC: 'SVOOC 超级闪充',
  PPS: 'PPS 快充',
  UFCS: 'UFCS 融合快充',
  VOOC: 'VOOC 闪充',
  PD: 'PD 充电',
  QC: 'QC 充电',
  DCP: 'DCP 标准充电',
  CDP: 'CDP 电脑高速口',
  SDP: 'SDP 标准USB口',
  WLS: 'WLS 无线充电',
  AIRVOOC: 'AIRVOOC 无线闪充',
};

let chgInited = false;
let chgPollTimer = null;
let chgCurrentFile = 'charging_hyper_mode_config.txt';
let chgEditorMode = 'visual';
let chgRawLines = [];
let chgParsedSections = [];
let chgActiveProto = 'SVOOC';
let chgSelectedIdx = 0;
let chgLiveTempDeci = 0;
let chgDraggingIdx = -1;
let chgChartBounds = null;
let chgIsDirty = false;
let chgIsBusy = false;
let chgSourceType = 'official';
let chgSourceMode = 'current';
let chgLastStatus = null;
let chgIsDualCell = localStorage.getItem('chg_dual_cell') === '1';
let chgZoomScale = 1;
let chgZoomCenterT = null;
let chgZoomCenterC = null;

function chgKsuExec(cmd) {
  return new Promise((resolve, reject) => {
    if (window.ksu && typeof window.ksu.exec === 'function') {
      const cb = 'chg_cb_' + Date.now() + '_' + Math.floor(Math.random() * 10000);
      window[cb] = (errno, stdout, stderr) => {
        delete window[cb];
        if (errno === 0) resolve(stdout || '');
        else reject(new Error(stderr || stdout || ('exit ' + errno)));
      };
      window.ksu.exec(cmd, '{}', cb);
    } else {
      reject(new Error('需要在 KernelSU WebUI 中运行'));
    }
  });
}

function chgToBase64(str) {
  const bytes = new TextEncoder().encode(str);
  let bin = '';
  for (const b of bytes) bin += String.fromCharCode(b);
  return btoa(bin);
}

function chgMarkDirty(flag) {
  chgIsDirty = flag;
}

function chgSetBusy(flag) {
  chgIsBusy = flag;
  for (const id of ['chgEnableSwitch']) {
    const el = $(id);
    if (el) el.disabled = flag;
  }
  syncFabState();
}

function chgToggleDualCell(checked) {
  chgIsDualCell = !!checked;
  localStorage.setItem('chg_dual_cell', chgIsDualCell ? '1' : '0');
  chgRenderMetrics();
}

let chgUserPickedProto = false;

function chgGetLiveShellTempDeci(s) {
  if (!s) return 0;
  const online = Number(s.usb_online) > 0;
  const fastActive = online && (Number(s.vooc_ing) > 0 || Number(s.pps_ing) > 0 || Number(s.fast_type) >= 2);
  const svT = Number(s.sv_temp) || 0;
  const shT = Number(s.shell_temp) || 0;
  if (fastActive && svT > 0 && svT < 900) return svT;
  if (shT > 0 && shT < 900) return shT;
  if (online && svT > 0 && svT < 900) return svT;
  const hEl = $('liveTemp');
  const m = hEl && hEl.textContent ? hEl.textContent.match(/([\d.]+)/) : null;
  return m ? Math.round((parseFloat(m[1]) || 0) * 10) : 0;
}

function chgFormatProtocol(s) {
  if (!s || Number(s.usb_online) === 0) return '未充电';
  const ft = Number(s.fast_type) || 0;
  const ping = Number(s.pps_ing) || 0;
  const ving = Number(s.vooc_ing) || 0;
  const sub = String(s.usb_sub || '').toUpperCase();
  const typ = String(s.usb_type || '').toUpperCase();
  const vsrc = String(s.vot_src || '').toUpperCase();
  if (ping === 3 || ping === 4 || sub.includes('UFCS') || typ.includes('UFCS') || vsrc === 'UFCS_CURR' || (ving !== 1 && ft === 6)) return 'UFCS';
  if (ping === 1 || ping === 2 || sub.includes('PPS') || typ.includes('PPS') || vsrc === 'PPS_CURR' || (ving !== 1 && ft === 5)) return 'PPS';
  if (ving === 1) return ft === 1 ? 'VOOC' : 'SVOOC';
  if (ping === 5 || ping === 6) return 'SVOOC';
  if (sub === 'PD' || sub === 'PD_DRP' || typ === 'USB_PD' || (ving !== 1 && ft === 3)) return 'PD';
  if (sub.includes('QC') || typ.includes('QC') || typ === 'USB_HVDCP' || typ === 'USB_HVDCP_3' || (ving !== 1 && ft === 4)) return 'QC';
  if (ft === 1) return 'VOOC';
  if ((ft === 2 || ft >= 0x11) && (sub === 'DCP' || typ === 'USB_DCP' || sub === '')) return 'SVOOC';
  if (sub === 'DCP' || typ === 'USB_DCP') return 'DCP';
  if (sub === 'CDP' || typ === 'USB_CDP') return 'CDP';
  if (sub === 'SDP' || typ === 'USB') return 'SDP';
  return s.usb_sub || s.usb_type || '标准充电';
}

function chgRenderMetrics() {
  if (!chgLastStatus) return;
  const vbat = Number(chgLastStatus.vbat) || 0;
  const soc = Number(chgLastStatus.soc);
  const curr = Number(chgLastStatus.curr) || 0;
  const tempC = chgLiveTempDeci / 10;
  const currA = curr / 1000;
  const watts = (Math.abs(vbat) * Math.abs(curr) / 1000000) * (chgIsDualCell ? 2 : 1);
  const online = Number(chgLastStatus.usb_online) !== 0;

  const tempEl = $('chgMTemp');
  if (tempEl) {
    tempEl.textContent = tempC.toFixed(1) + '°C';
    tempEl.style.color = tempC >= 45 ? 'var(--md-error)' : tempC >= 39 ? 'var(--md-warn)' : 'var(--md-primary)';
  }

  const shellWrap = $('chgMShellWrap');
  const shellEl = $('chgMShellTemp');
  if (shellWrap && shellEl) {
    const shDeci = chgGetLiveShellTempDeci(chgLastStatus);
    const shC = shDeci > 0 ? shDeci / 10 : 0;
    if (shC > 0) {
      shellEl.textContent = shC.toFixed(1) + '°C';
      shellEl.style.color = shC >= 45 ? 'var(--md-error)' : shC >= 41 ? 'var(--md-warn)' : 'var(--md-primary)';
      shellWrap.style.display = 'inline-flex';
    } else {
      shellWrap.style.display = 'none';
    }
  }

  const pwrEl = $('chgMPower');
  if (pwrEl) {
    pwrEl.textContent = watts.toFixed(1) + ' W';
    pwrEl.style.color = online ? 'var(--md-primary)' : 'var(--md-on-surface-variant)';
  }

  const currEl = $('chgMCurr');
  if (currEl) {
    currEl.textContent = (online ? Math.abs(currA) : currA).toFixed(2) + 'A';
    currEl.style.color = online ? 'var(--md-on-surface)' : 'var(--md-warn)';
    currEl.style.fontWeight = '600';
  }

  const ibusEl = $('chgMIbus');
  if (ibusEl) {
    const ibus = Number(chgLastStatus.ibus) || 0;
    const vbus = Number(chgLastStatus.vbus) || 0;
    if (online && (ibus > 0 || vbus > 0)) {
      const parts = [];
      if (ibus > 0) parts.push('充电器电流 ' + (ibus / 1000).toFixed(2) + 'A');
      if (vbus > 0) parts.push((vbus / 1000).toFixed(2) + 'V');
      ibusEl.textContent = parts.join(' · ');
      ibusEl.style.display = 'block';
    } else {
      ibusEl.textContent = '';
      ibusEl.style.display = 'none';
    }
  }

  const socEl = $('chgMSoc');
  if (socEl) socEl.textContent = Number.isFinite(soc) && soc >= 0 ? (soc + '%') : '--%';
  const chipSocEl = $('chgMChipSoc');
  if (chipSocEl) {
    const chipSoc = chgLastStatus.chip_soc !== undefined ? Number(chgLastStatus.chip_soc) : -1;
    if (Number.isFinite(chipSoc) && chipSoc >= 0) {
      chipSocEl.textContent = '真实 ' + chipSoc + '%';
      chipSocEl.style.display = 'block';
    } else {
      chipSocEl.style.display = 'none';
    }
  }
  const vbatEl = $('chgMVbat');
  if (vbatEl) vbatEl.textContent = vbat > 0 ? ((vbat / 1000).toFixed(2) + ' V') : '-- V';
  const cycWrap = $('chgMCycleWrap');
  const cycEl = $('chgMCycle');
  if (cycWrap && cycEl) {
    const cyc = chgLastStatus.cycle_count !== undefined ? Number(chgLastStatus.cycle_count) : -1;
    if (Number.isFinite(cyc) && cyc >= 0) {
      cycEl.textContent = cyc + '次';
      cycWrap.style.display = 'inline-flex';
    } else {
      cycWrap.style.display = 'none';
    }
  }

  const protoEl = $('chgMProto');
  if (protoEl) {
    const proto = chgFormatProtocol(chgLastStatus);
    const rawNego = Number(chgLastStatus.nego_pwr) || 0;
    const negoW = rawNego >= 1000 ? Math.round(rawNego / 1000) : rawNego;
    protoEl.textContent = (online && negoW > 0) ? `${proto} · 协商 ${negoW}W` : proto;
    protoEl.style.color = online ? 'var(--md-primary)' : 'var(--md-on-surface-variant)';
  }
  chgRenderVoters(chgLastStatus);
}

const CHG_VOTER_LABEL_MAP = {
  DEF_VOTER: '默认上限',
  SPEC_VOTER: '规格限流',
  BCC_VOTER: '智能限流',
  LED_ON_VOTER: '亮屏限流',
  USER_VOTER: '用户/温控',
  HIDL_VOTER: 'HAL温控',
  FFC_VOTER: 'FFC末段',
  EIS_VOTER: 'EIS限流',
  SLOW_CHG_VOTER: '慢充限制',
  NON_STANDARD_VOTER: '非标限流',
  COOL_DOWN_VOTER: '温控降档',
  TEMP_VOTER: '温度限流',
  THERM_VOTER: '温控限流',
  BATT_CURVE_VOTER: 'DTBO曲线',
  BAD_SUB_BTB_VOTER: 'BTB异常',
  BAD_SUBBOARD_VOTER: '小板异常',
};

function chgRenderVoters(s) {
  const row = $('chgVoterRow');
  const srcTag = $('chgVoterSrcTag');
  const pill = $('chgBottleneckPill');
  if (!row || !s) return;
  const online = Number(s.usb_online) !== 0;
  const vbatV = (Number(s.vbat) || 0) / 1000;
  let items = [];
  let srcLabel = '';
  let diagText = online ? '快充正常' : '未连接充电器';
  let diagCls = online ? 'ok' : '';

  if (online && s.vp_votes && String(s.vp_votes).includes(',')) {
    const parts = String(s.vp_votes).split(',').map(Number);
    if (parts.length >= 4 && parts.every(n => Number.isFinite(n))) {
      const [maxC, apC, tempC, fullC] = parts;
      srcLabel = '· SVOOC (充电器电流)';
      items = [
        { label: 'DTBO曲线', ma: maxC * 100, text: maxC > 0 ? (maxC / 10).toFixed(1) + ' A' : '--' },
        { label: '上层温控', ma: apC * 100, text: apC > 0 ? (apC / 10).toFixed(1) + ' A' : '--' },
        { label: '电池温度', ma: tempC * 100, text: tempC > 0 ? (tempC / 10).toFixed(1) + ' A' : '--' },
        { label: '满电限流', ma: fullC > 0 ? fullC * 100 : Infinity, text: fullC > 0 ? (fullC / 10).toFixed(1) + ' A' : '不限' },
      ];
      const eff = Math.min(
        maxC > 0 ? maxC : Infinity,
        apC > 0 ? apC : Infinity,
        tempC > 0 ? tempC : Infinity,
        fullC > 0 ? fullC : Infinity
      );
      if (fullC > 0 && fullC <= eff) {
        diagText = (vbatV >= 4.4 ? '满电电压保护 ' : '满电/壳温限流 ') + (fullC / 10).toFixed(1) + 'A';
        diagCls = 'warn';
      } else if (apC > 0 && apC <= eff) {
        if (Number(s.sv_ready) === 1 && Number(s.sv_en) === 1) {
          diagText = (Number(s.sv_vp_ok) === 1 ? '内核曲线直控 ' : '内核阶梯接管 ') + (apC / 10).toFixed(1) + 'A';
          diagCls = 'ok';
        } else {
          diagText = '受限于上层温控 ' + (apC / 10).toFixed(1) + 'A';
          diagCls = 'err';
        }
      } else if (maxC > 0 && maxC <= eff) {
        diagText = (vbatV >= 4.4 ? '高电压降档 ' : '电芯曲线上限 ') + (maxC / 10).toFixed(1) + 'A';
        diagCls = 'warn';
      } else if (tempC > 0 && tempC <= eff) {
        diagText = '受限于电池温区 ' + (tempC / 10).toFixed(1) + 'A';
        diagCls = 'err';
      }
    }
  }

  if (items.length === 0 && s.vot_items) {
    const srcName = String(s.vot_src || '');
    const domainTag = (srcName === 'VOOC_CURR' || srcName === 'PPS_CURR' || srcName === 'UFCS_CURR' || srcName === 'WIRED_ICL')
      ? ' (充电器电流)'
      : (srcName === 'WIRED_FCC' || srcName === 'FCC') ? ' (电池电流)' : '';
    srcLabel = srcName ? ('· ' + srcName + domainTag) : '';
    const raw = String(s.vot_items).split(',').filter(Boolean);
    items = raw.map(pair => {
      const idx = pair.indexOf(':');
      const k = idx >= 0 ? pair.slice(0, idx) : pair;
      const v = idx >= 0 ? Number(pair.slice(idx + 1)) : NaN;
      const label = CHG_VOTER_LABEL_MAP[k] || k.replace(/_VOTER$/, '');
      const valid = Number.isFinite(v) && v > 0;
      return {
        label,
        ma: valid ? v : Infinity,
        text: valid ? (v >= 100 ? (v / 1000).toFixed(2).replace(/\.?0+$/, '') + ' A' : String(v)) : '--',
      };
    });
    if (online && items.length > 0) {
      let minIt = null;
      for (const it of items) {
        if (Number.isFinite(it.ma) && (!minIt || it.ma < minIt.ma)) minIt = it;
      }
      if (minIt) {
        diagText = '受限于 ' + minIt.label + ' ' + minIt.text;
        diagCls = (minIt.ma <= 1500) ? 'err' : 'warn';
      }
    }
  }
  if (srcTag) srcTag.textContent = srcLabel;
  if (pill) {
    pill.textContent = diagText;
    pill.className = 'chg-bottleneck' + (diagCls ? (' ' + diagCls) : '');
  }

  if (!online && items.length === 0) {
    row.style.gridTemplateColumns = '1fr';
    row.innerHTML = '<div class="tele-cell"><div class="tele-label">限流明细</div><div class="tele-val" style="color:var(--md-on-surface-variant)">未连接充电器</div></div>';
    return;
  }

  if (items.length === 0) {
    row.style.gridTemplateColumns = '1fr';
    row.innerHTML = '<div class="tele-cell"><div class="tele-label">限流明细</div><div class="tele-val">--</div></div>';
    return;
  }

  const esc = str => String(str).replace(/[&<>"']/g, c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
  const positiveVals = items.map(it => it.ma).filter(v => Number.isFinite(v) && v > 0);
  const minMa = positiveVals.length ? Math.min(...positiveVals) : null;
  const cols = Math.min(Math.max(items.length, 1), 4);
  row.style.gridTemplateColumns = `repeat(${cols}, 1fr)`;
  row.innerHTML = items.map(it => {
    const isMin = online && minMa !== null && it.ma === minMa;
    const valColor = isMin ? '' : (online ? 'color:var(--md-primary)' : 'color:var(--md-on-surface-variant)');
    return `<div class="tele-cell${isMin ? ' voter-min' : ''}">` +
      `<div class="tele-label">${esc(it.label)}</div>` +
      `<div class="tele-val" style="${valColor}">${esc(it.text)}</div>` +
      `</div>`;
  }).join('');
}

let _chgStatusLoading = false;

async function chgRefreshStatus() {
  if (_chgStatusLoading) return;
  _chgStatusLoading = true;
  try {
    const out = await chgKsuExec(`sh "${CHG_CTL}" status`);
    const s = JSON.parse(out.trim());
    chgLastStatus = s;
    const nextTemp = Number(s.temp) || 0;
    const tempChanged = nextTemp !== chgLiveTempDeci;
    chgLiveTempDeci = nextTemp;
    chgRenderMetrics();
    const sw = $('chgEnableSwitch');
    if (sw && !chgIsBusy && !_chgSwitchesDirty) sw.checked = !!s.injected;
    const badge = $('chgInjectBadge');
    if (badge) {
      if (s.injected) {
        badge.textContent = 'Hook 已注入';
        badge.style.backgroundColor = 'var(--md-primary-container)';
        badge.style.color = 'var(--md-on-primary-container)';
      } else {
        badge.textContent = '未注入 (原厂)';
        badge.style.backgroundColor = 'var(--md-surface-container-highest)';
        badge.style.color = 'var(--md-on-surface-variant)';
      }
    }
    const mtkCard = $('mtkChgCoolerCard');
    if (mtkCard) {
      if (s.mtk_supported) {
        mtkCard.style.display = '';
        mtkCard.style.opacity = '';
        mtkCard.style.pointerEvents = '';
        const mtkSw = $('mtkChgDisableSwitch');
        if (mtkSw) {
          mtkSw.disabled = false;
          if (!chgIsBusy && !_chgSwitchesDirty) mtkSw.checked = !!s.mtk_chg_disabled;
        }
        const mtkBadge = $('mtkChgBadge');
        if (mtkBadge) {
          if (s.mtk_chg_disabled) {
            mtkBadge.textContent = '已关闭限流';
            mtkBadge.style.backgroundColor = 'var(--md-primary-container)';
            mtkBadge.style.color = 'var(--md-on-primary-container)';
          } else {
            mtkBadge.textContent = '原厂生效';
            mtkBadge.style.backgroundColor = 'var(--md-surface-container-highest)';
            mtkBadge.style.color = 'var(--md-on-surface-variant)';
          }
        }
        const mtkSub = $('mtkChgSub');
        if (mtkSub) {
          const apC = ((Number(s.ap_ntc) || 0) / 1000).toFixed(1);
          const st = Number(s.mtk_cooler_state) || 0;
          mtkSub.textContent = `劫持 thermal_core · 主板 ap_ntc ${apC}°C · 限流档位 ${st}（原厂 43°C 起限）`;
        }
      } else {
        mtkCard.style.display = '';
        mtkCard.style.opacity = '0.5';
        mtkCard.style.pointerEvents = 'none';
        const mtkSw = $('mtkChgDisableSwitch');
        if (mtkSw) {
          mtkSw.disabled = true;
          mtkSw.checked = false;
        }
        const mtkBadge = $('mtkChgBadge');
        if (mtkBadge) {
          mtkBadge.textContent = '不支持';
          mtkBadge.style.backgroundColor = 'var(--md-surface-container-highest)';
          mtkBadge.style.color = 'var(--md-on-surface-variant)';
        }
        const mtkSub = $('mtkChgSub');
        if (mtkSub) mtkSub.textContent = '未检测到 MTK 充电温控节点';
      }
    }
    const votCard = $('votableCard');
    if (votCard) {
      if (s.votable_supported) {
        votCard.style.display = '';
        const wr = !!s.votable_writable;
        const pBadge = $('votablePermBadge');
        if (pBadge) {
          pBadge.textContent = wr ? (s.cd_force_active ? '强控生效中' : '可强控') : '仅监控 · 内核只读';
          pBadge.style.backgroundColor = (wr && (s.cd_force_active || s.chg_force_active))
            ? 'var(--md-primary-container)'
            : 'var(--md-surface-container-highest)';
          pBadge.style.color = (wr && (s.cd_force_active || s.chg_force_active))
            ? 'var(--md-on-primary-container)'
            : 'var(--md-on-surface-variant)';
        }
        const cdSw = $('votableCooldownSwitch');
        if (cdSw && !chgIsBusy) {
          cdSw.checked = !!s.cd_force_active && Number(s.cd_force_val) === 0;
          cdSw.disabled = !wr;
        }
        const vSub = $('votableSub');
        if (vSub) {
          const cdText = s.cd_eff || '--';
          const chgText = s.chg_vname ? `${s.chg_vname}: ${s.chg_eff || '--'}` : '电流投票: --';
          vSub.textContent = `COOL_DOWN: ${cdText} · ${chgText}`;
        }
        const currCtrl = $('votableCurrCtrl');
        if (currCtrl) {
          currCtrl.style.opacity = wr ? '1' : '0.45';
          ['votableCurrSelect', 'votableCurrInput', 'btnVotableApply', 'btnVotableClear'].forEach(id => {
            const el = $(id);
            if (el) el.disabled = !wr;
          });
        }
      } else {
        votCard.style.display = 'none';
      }
    }
    const svCard = $('svoocTuneCard');
    if (svCard) {
      svCard.style.display = '';
      const koBadge = $('svoocKoBadge');
      const svBadge = $('svoocTuneBadge');
      const svSub = $('svoocTuneSub');
      const svSw = $('svoocTuneSwitch');
      const hasKo = !!s.sv_ko;
      const loaded = !!s.sv_loaded;
      const en = Number(s.sv_en) === 1;
      const ready = Number(s.sv_ready) === 1;
      if (koBadge) {
        if (loaded) {
          const tag = s.sv_ko_tag ? ` (${s.sv_ko_tag})` : '';
          koBadge.textContent = `KO 已加载${tag}`;
          koBadge.style.backgroundColor = 'var(--chg-ok-bg)';
          koBadge.style.color = 'var(--chg-ok)';
        } else if (hasKo) {
          koBadge.textContent = 'KO 未加载';
          koBadge.style.backgroundColor = 'var(--md-error-container)';
          koBadge.style.color = 'var(--md-error)';
        } else {
          koBadge.textContent = 'KO 缺失/未适配';
          koBadge.style.backgroundColor = 'var(--md-error-container)';
          koBadge.style.color = 'var(--md-error)';
        }
      }
      if (svSw && !chgIsBusy && !_chgSwitchesDirty) {
        svSw.checked = loaded && en;
        svSw.disabled = !hasKo && !loaded;
      }
      if (svSub) {
        if (!hasKo && !loaded) {
          svSub.textContent = '当前内核版本未找到匹配的 svooc_tune.ko';
        } else if (Number(s.sv_vp_ok) === 1) {
          const modeTxt = Number(s.sv_mode) === 0 ? '探进模式(功率优先)' : 'FAS(温度优先)';
          const cur = (loaded && en && ready && Number(s.usb_online) > 0 && Number(s.sv_out) > 0)
            ? ` · 壳温 ${(chgGetLiveShellTempDeci(s)/10).toFixed(1)}°C → ${(Number(s.sv_out)/10).toFixed(1)}A`
            : '';
          svSub.textContent = `voocphy 直控已就绪 · ${modeTxt}${cur}`;
        } else {
          const isMa = Number(s.sv_max) > 100;
          const unit = isMa ? 'mA' : '档';
          const bnd = ready ? `[${s.sv_min}..${s.sv_max}${unit}] (原厂红线 ${(Number(s.sv_smax)/10).toFixed(1)}°C)` : '插电触发一次后自动探测';
          const cur = (loaded && en && ready && Number(s.usb_online) > 0 && Number(s.sv_out) > 0) ? ` · 当前壳温 ${(chgGetLiveShellTempDeci(s)/10).toFixed(1)}°C → ${s.sv_out}${unit}` : '';
          svSub.textContent = `${isMa ? '原厂电流范围' : '原厂档位范围'}: ${bnd}${cur}`;
        }
      }
      if ((hasKo || loaded) && !_svTuneUserEditing && !chgIsBusy) {
        if ($('svStepsInput') && s.sv_steps) $('svStepsInput').value = s.sv_steps;
        if ($('svHoldInput') && s.sv_hold !== undefined) $('svHoldInput').value = s.sv_hold;
        if ($('svHystInput') && s.sv_hyst !== undefined) $('svHystInput').value = svDeciToStr(s.sv_hyst);
        if ($('svSlopeInput') && s.sv_slope !== undefined) $('svSlopeInput').value = svDeciToStr(s.sv_slope);
        if ($('svSafeTempInput') && s.sv_safe !== undefined) {
          const v = svDeciToStr(s.sv_safe);
          $('svSafeTempInput').value = v;
          if ($('svSafeTempSlider')) $('svSafeTempSlider').value = v;
        }
        if ($('svBattTempInput') && s.sv_btemp !== undefined) {
          const v = svDeciToStr(s.sv_btemp);
          $('svBattTempInput').value = v;
          if ($('svBattTempSlider')) $('svBattTempSlider').value = v;
        }
        if ($('svCoolHystInput') && s.sv_cool !== undefined) {
          const v = svDeciToStr(s.sv_cool);
          $('svCoolHystInput').value = v;
          if ($('svCoolHystSlider')) $('svCoolHystSlider').value = v;
        }
        if ($('svStopSocInput') && s.sv_soc !== undefined) {
          $('svStopSocInput').value = s.sv_soc;
          if ($('svStopSocSlider') && Number(s.sv_soc) >= 50) $('svStopSocSlider').value = s.sv_soc;
        }
        if ($('svApMaxInput') && s.sv_ap !== undefined) {
          const v = svDeciToStr(s.sv_ap);
          $('svApMaxInput').value = v;
          if ($('svApMaxSlider') && Number(v) >= 45) $('svApMaxSlider').value = v;
        }
        if ($('svBypassFullSwitch') && s.sv_full !== undefined) $('svBypassFullSwitch').checked = Number(s.sv_full) === 1;
        if ($('svDebugLogSwitch') && s.sv_debug !== undefined) $('svDebugLogSwitch').checked = Number(s.sv_debug) === 1;
        if ($('svBypassLedSwitch') && s.sv_led !== undefined) $('svBypassLedSwitch').checked = Number(s.sv_led) === 1;
        if ($('svBypassSmartSwitch') && s.sv_smart !== undefined) $('svBypassSmartSwitch').checked = Number(s.sv_smart) === 1;
        if ($('svCtrlModeSelect') && s.sv_mode !== undefined) {
          $('svCtrlModeSelect').value = String(Number(s.sv_mode) === 0 ? 0 : 1);
          svOnModeChange();
        }
        if ($('svTargetTempInput') && s.sv_target_t !== undefined) {
          const v = svDeciToStr(s.sv_target_t);
          $('svTargetTempInput').value = v;
          if ($('svTargetTempSlider')) $('svTargetTempSlider').value = v;
        }
        if ($('svPidProfileSelect') && s.sv_pid_prof !== undefined) {
          svSetPidProfile(s.sv_pid_prof, false);
        }
        if ($('svProtoModeSelect') && s.sv_proto !== undefined) {
          svSetProtoMode(s.sv_proto, false);
        }
      }
      const fasTel = $('svFasTelemetry');
      if (fasTel) {
        const isFas = Number(s.sv_mode) !== 0;
        const hasShell = Number(s.shell_temp) > 0;
        const chTag = hasShell ? '三通道(后壳+电芯+主板)' : '双通道(电芯+主板)';
        const rsnMap = ['', '壳温主导', '电芯主导', 'AP护栏锁升', '外热/游戏锁升', '原厂CV恒压', '安全旁路'];
        if (loaded && en && isFas && Number(s.usb_online) > 0) {
          const sl = (Number(s.sv_slope_now || 0) / 10).toFixed(1);
          const pw = (Number(s.sv_pwr_mw || 0) / 1000).toFixed(1);
          const rsn = rsnMap[Number(s.sv_limit_reason || 0)] || '';
          const extNum = Number(s.sv_ext_heat || 0);
          const ext = extNum === 1 ? ' · ⚠️ 游戏SoC外热' : (extNum === 2 ? ' · ⚠️ 散热受限' : '');
          const rsnTxt = rsn ? ` · [${rsn}]` : '';
          fasTel.textContent = `${chTag} · 温升 ${Number(sl) > 0 ? '+' : ''}${sl}°C/分 · 功率 ${pw}W${rsnTxt}${ext}`;
        } else {
          fasTel.textContent = `${chTag} · 自动屏蔽外部软限流（严格保留旁路充电与红线）`;
        }
      }
      const probeTel = $('svProbeTelemetry');
      if (probeTel) {
        const isProbe = Number(s.sv_mode) === 0;
        if (loaded && en && isProbe && Number(s.usb_online) > 0) {
          const idxNum = Number(s.sv_idx);
          const stepTxt = idxNum >= 0 ? `第 ${idxNum + 1} 档` : '待机';
          const sl = (Number(s.sv_slope_now || 0) / 10).toFixed(1);
          const outA = Number(s.sv_out) > 0 ? `${(Number(s.sv_out) / 10).toFixed(1)}A` : '--';
          probeTel.textContent = `探进运行中 · ${stepTxt} · 温升 ${Number(sl) > 0 ? '+' : ''}${sl}°C/分 · 目标 ${outA}`;
        } else {
          probeTel.textContent = '探进待机 · 低温段优先拉满硬件/电压上限，升温逐档回落，降温企稳后自动试探升档';
        }
      }
    }
    const protoSwitched = chgAutoMatchLiveProto(s);
    if (!protoSwitched && chgEditorMode === 'visual' && tempChanged && chgDraggingIdx === -1) chgRenderChart();
    chgRenderProtoBar();
    chgUpdateSourceBtns();
  } catch (e) {
    const badge = $('chgInjectBadge');
    if (badge) {
      badge.textContent = '读取失败';
      badge.style.backgroundColor = 'var(--md-error-container)';
      badge.style.color = 'var(--md-on-error-container)';
    }
  } finally {
    _chgStatusLoading = false;
  }
}

async function chgSysCtrl(act) {
  try {
    const out = await chgKsuExec(`sh "${CHG_CTL}" ${act}`);
    logOut(out || 'OK');
    toast(act === 'disable' ? '已停用 Hook 并重启充电服务' : (act === 'enable' ? '已注入充电 Hook' : '已重启充电服务'));
    await chgRefreshStatus();
  } catch (e) {
    logOut('充电服务控制失败: ' + e.message);
    toast('操作失败: ' + e.message);
  }
}

function chgParseConfigText(text) {
  chgRawLines = text.replace(/\r\n/g, '\n').split('\n');
  chgParsedSections = [];
  let cur = null;
  chgRawLines.forEach((line, idx) => {
    const t = line.trim();
    if (t.endsWith('_THERMAL_CONTROL_START')) {
      cur = { name: t.replace('_THERMAL_CONTROL_START', ''), startIdx: idx, endIdx: -1, rows: [] };
    } else if (t.endsWith('_THERMAL_CONTROL_END') && cur) {
      cur.endIdx = idx;
      chgParsedSections.push(cur);
      cur = null;
    } else if (cur && /^\d+\s*,\s*\d+\s*,\s*\d+$/.test(t)) {
      const parts = t.split(',').map(x => x.trim());
      cur.rows.push({ temp: Number(parts[0]), curr: Number(parts[1]), hyst: Number(parts[2]) });
    }
  });
  chgParsedSections.sort((a, b) => {
    const ia = CHG_PROTO_ORDER.indexOf(a.name);
    const ib = CHG_PROTO_ORDER.indexOf(b.name);
    return (ia === -1 ? 99 : ia) - (ib === -1 ? 99 : ib);
  });
  if (!chgParsedSections.find(s => s.name === chgActiveProto) && chgParsedSections.length) {
    chgActiveProto = chgParsedSections[0].name;
  }
  chgSelectedIdx = 0;
}

function chgGetActiveSection() {
  return chgParsedSections.find(s => s.name === chgActiveProto) || null;
}

function chgSerializeVisualToText() {
  const out = [...chgRawLines];
  const byLine = [...chgParsedSections].sort((a, b) => b.startIdx - a.startIdx);
  for (const sec of byLine) {
    if (sec.endIdx <= sec.startIdx) continue;
    const newRows = sec.rows.map(r => {
      const h = String(Math.max(0, Math.round(r.hyst))).padStart(2, '0');
      return `${Math.round(r.temp)},${Math.round(r.curr)},${h}`;
    });
    out.splice(sec.startIdx + 1, sec.endIdx - sec.startIdx - 1, ...newRows);
  }
  return out.join('\n');
}

function chgAutoMatchLiveProto(s) {
  if (chgUserPickedProto || chgIsDirty || chgDraggingIdx !== -1 || !chgParsedSections.length) return false;
  if (!s || Number(s.usb_online) === 0) return false;
  const live = chgFormatProtocol(s);
  if (!live || live === chgActiveProto) return false;
  if (!chgParsedSections.some(sec => sec.name === live)) return false;
  chgSelectProto(live, false);
  return true;
}

function chgRenderProtoBar() {
  const sel = $('chgProtoSelect');
  if (!sel) return;
  const liveProto = (chgLastStatus && Number(chgLastStatus.usb_online) !== 0) ? chgFormatProtocol(chgLastStatus) : '';
  sel.innerHTML = chgParsedSections.map(s => {
    const label = CHG_PROTO_NAMES[s.name] || s.name;
    const maxCurr = s.rows.length ? Math.max(...s.rows.map(r => r.curr)) : 0;
    const currTag = maxCurr > 0 ? ` · 最高 ${(maxCurr / 1000).toFixed(1)}A` : '';
    const liveTag = (liveProto && s.name === liveProto) ? ' · 当前' : '';
    return `<option value="${s.name}" ${s.name === chgActiveProto ? 'selected' : ''}>${label} (${s.rows.length}档${currTag}${liveTag})</option>`;
  }).join('');
}

function chgUpdateZoomBadge() {
  const btn = $('chgBtnZoomReset');
  if (btn) btn.textContent = chgZoomScale.toFixed(1) + 'x';
}

function chgResetZoom() {
  chgZoomScale = 1;
  chgZoomCenterT = null;
  chgZoomCenterC = null;
  chgUpdateZoomBadge();
  chgRenderChart();
}

function chgZoomChart(factor, anchorT, anchorC) {
  if (!chgChartBounds) return;
  const nextScale = Math.max(1, Math.min(5, chgZoomScale * factor));
  if (nextScale === 1) {
    chgResetZoom();
    return;
  }
  const { minT, maxT, minC, maxC, baseMinT, baseMaxT, baseMinC, baseMaxC } = chgChartBounds;
  const curCenterT = (minT + maxT) / 2;
  const curCenterC = (minC + maxC) / 2;
  if (anchorT !== undefined && anchorC !== undefined) {
    chgZoomCenterT = anchorT + (curCenterT - anchorT) * (chgZoomScale / nextScale);
    chgZoomCenterC = anchorC + (curCenterC - anchorC) * (chgZoomScale / nextScale);
  } else if (chgZoomCenterT === null) {
    const sec = chgGetActiveSection();
    const sel = sec && sec.rows[chgSelectedIdx];
    chgZoomCenterT = sel ? sel.temp : (baseMinT + baseMaxT) / 2;
    chgZoomCenterC = sel ? sel.curr : (baseMinC + baseMaxC) / 2;
  }
  chgZoomScale = nextScale;
  chgUpdateZoomBadge();
  chgRenderChart();
}

function chgSelectProto(name, fromUser) {
  if (fromUser) chgUserPickedProto = true;
  chgActiveProto = name;
  chgSelectedIdx = 0;
  chgResetZoom();
  chgRenderProtoBar();
  chgRenderChart();
  chgRenderNodePanel();
  chgSyncCurveSliderFromActive();
}

function chgSelectRow(idx) {
  const sec = chgGetActiveSection();
  if (!sec || !sec.rows[idx]) return;
  chgSelectedIdx = idx;
  document.querySelectorAll('#chgNodePanel .chg-lvl-row').forEach((row, i) => {
    row.classList.toggle('active-lvl', i === idx);
  });
  chgRenderChart();
}

function chgRenderChart() {
  const svg = $('chgCurveSvg');
  if (!svg) return;
  const sec = chgGetActiveSection();
  if (!sec || !sec.rows.length) {
    svg.innerHTML = '<text x="300" y="180" text-anchor="middle" fill="var(--md-on-surface-variant)" font-size="14">该协议暂无曲线数据</text>';
    return;
  }

  const rows = sec.rows;
  if (chgSelectedIdx >= rows.length) chgSelectedIdx = rows.length - 1;

  const pad = { l: 42, r: 22, t: 26, b: 30 };
  const W = 460, H = 320;
  const pw = W - pad.l - pad.r;
  const ph = H - pad.t - pad.b;

  const temps = rows.map(r => r.temp);
  const minHystT = Math.min(...rows.map(r => r.temp - (r.hyst || 0)));
  const currs = rows.map(r => r.curr);
  const rawMinT = Math.min(...temps, minHystT);
  const rawMaxT = Math.max(...temps);
  const baseMinT = rawMinT - 10;
  const baseMaxT = Math.max(rawMinT + 25, rawMaxT + 10);
  const baseMaxC = Math.max(2000, Math.ceil((Math.max(...currs) + 500) / 1000) * 1000);
  const baseMinC = 0;

  let minT = baseMinT, maxT = baseMaxT, minC = baseMinC, maxC = baseMaxC;
  if (chgZoomScale > 1.001) {
    const spanT = Math.max(15, (baseMaxT - baseMinT) / chgZoomScale);
    const spanC = Math.max(1000, (baseMaxC - baseMinC) / chgZoomScale);
    const cT = chgZoomCenterT !== null ? chgZoomCenterT : (baseMinT + baseMaxT) / 2;
    const cC = chgZoomCenterC !== null ? chgZoomCenterC : (baseMinC + baseMaxC) / 2;
    minT = Math.max(baseMinT - 10, Math.min(baseMaxT + 10 - spanT, cT - spanT / 2));
    maxT = minT + spanT;
    minC = Math.max(0, Math.min(baseMaxC - spanC, cC - spanC / 2));
    maxC = minC + spanC;
    chgZoomCenterT = (minT + maxT) / 2;
    chgZoomCenterC = (minC + maxC) / 2;
  }

  chgChartBounds = { pad, W, H, pw, ph, minT, maxT, minC, maxC, baseMinT, baseMaxT, baseMinC, baseMaxC };

  const xOf = t => pad.l + ((t - minT) / Math.max(5, maxT - minT)) * pw;
  const yOf = c => pad.t + ph - ((c - minC) / Math.max(500, maxC - minC)) * ph;

  const parts = [];
  parts.push(`<defs>
    <linearGradient id="chgAreaGrad" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0%" stop-color="var(--md-primary)" stop-opacity="0.28"/>
      <stop offset="100%" stop-color="var(--md-primary)" stop-opacity="0.02"/>
    </linearGradient>
    <clipPath id="chgPlotClip">
      <rect x="${pad.l - 12}" y="${pad.t - 12}" width="${pw + 24}" height="${ph + 24}"/>
    </clipPath>
  </defs>`);

  const ySteps = 4;
  for (let i = 0; i <= ySteps; i++) {
    const c = minC + ((maxC - minC) / ySteps) * i;
    const y = yOf(c);
    parts.push(`<line x1="${pad.l}" y1="${y}" x2="${W - pad.r}" y2="${y}" stroke="var(--md-outline-variant)" stroke-opacity="0.45" stroke-dasharray="3,4"/>`);
    parts.push(`<text x="${pad.l - 5}" y="${y + 4}" text-anchor="end" fill="var(--md-on-surface-variant)" font-size="11.5">${(c / 1000).toFixed(1)}A</text>`);
  }

  const tSpan = maxT - minT;
  const tStep = tSpan <= 25 ? 5 : 10;
  const firstTick = Math.ceil(minT / tStep) * tStep;
  for (let t = firstTick; t <= maxT; t += tStep) {
    const x = xOf(t);
    parts.push(`<line x1="${x}" y1="${pad.t}" x2="${x}" y2="${H - pad.b}" stroke="var(--md-outline-variant)" stroke-opacity="0.35" stroke-dasharray="3,4"/>`);
    const label = tStep === 5 ? (t / 10).toFixed(1) : (t / 10).toFixed(0);
    parts.push(`<text x="${x}" y="${H - pad.b + 18}" text-anchor="middle" fill="var(--md-on-surface-variant)" font-size="11.5">${label}℃</text>`);
  }

  const isCpProto = (sec.name === 'SVOOC' || sec.name === 'VOOC' || sec.name === 'PPS' || sec.name === 'UFCS');
  const axisHintEl = $('chgChartAxisHint');
  if (axisHintEl) {
    axisHintEl.innerHTML = isCpProto
      ? '曲线纵轴为 <b>电荷泵输入电流 (ibus)</b>：2:1 降压时<b>入电池电流 ≈ 设定值 × 2</b>（例：3.5A 档 ≈ 6.5A 入电池；1:1 直充约 × 1）'
      : '曲线纵轴为 <b>有线充电电流上限 (A)</b>';
  }

  parts.push(`<g clip-path="url(#chgPlotClip)">`);
  const svLiveT = chgGetLiveShellTempDeci(chgLastStatus);
  const chartLiveT = (svLiveT > 0 && svLiveT < 900) ? svLiveT : chgLiveTempDeci;
  const liveLblPrefix = (svLiveT > 0 && svLiveT < 900) ? '壳温' : '电池';
  const hasLiveT = chartLiveT > 0 && chartLiveT < 900;
  if (hasLiveT && chartLiveT >= minT && chartLiveT <= maxT) {
    const lx = xOf(chartLiveT);
    parts.push(`<line x1="${lx}" y1="${pad.t}" x2="${lx}" y2="${H - pad.b}" stroke="var(--chg-ok)" stroke-width="1.8" stroke-dasharray="4,3"/>`);
  }

  const sortedForLine = [...rows].sort((a, b) => a.temp - b.temp);
  const firstPtX = xOf(sortedForLine[0].temp);
  const firstPtY = yOf(sortedForLine[0].curr);
  if (firstPtX > pad.l) {
    parts.push(`<line x1="${pad.l}" y1="${firstPtY.toFixed(1)}" x2="${firstPtX.toFixed(1)}" y2="${firstPtY.toFixed(1)}" stroke="var(--md-primary)" stroke-width="2.4" stroke-dasharray="5,4" opacity="0.7"/>`);
  }
  const pts = sortedForLine.map(r => `${xOf(r.temp).toFixed(1)},${yOf(r.curr).toFixed(1)}`);
  const areaPts = [`${pad.l.toFixed(1)},${yOf(minC).toFixed(1)}`, `${pad.l.toFixed(1)},${firstPtY.toFixed(1)}`, ...pts, `${xOf(sortedForLine[sortedForLine.length - 1].temp).toFixed(1)},${yOf(minC).toFixed(1)}`];
  parts.push(`<polygon points="${areaPts.join(' ')}" fill="url(#chgAreaGrad)"/>`);
  parts.push(`<polyline points="${pts.join(' ')}" fill="none" stroke="var(--md-primary)" stroke-width="3" stroke-linecap="round" stroke-linejoin="round"/>`);

  rows.forEach((r, idx) => {
    const x = xOf(r.temp);
    const y = yOf(r.curr);
    const isSel = idx === chgSelectedIdx;
    const hx = xOf(r.temp - r.hyst);
    if (hx < x) {
      parts.push(`<line x1="${hx}" y1="${y}" x2="${x}" y2="${y}" stroke="var(--chg-warn)" stroke-width="2" stroke-dasharray="3,3" opacity="0.85"/>`);
      parts.push(`<circle cx="${hx}" cy="${y}" r="2.2" fill="var(--chg-warn)" opacity="0.85"/>`);
    }
    if (isSel) {
      parts.push(`<circle cx="${x}" cy="${y}" r="11" fill="var(--md-primary)" opacity="0.22"/>`);
    }
    parts.push(`<circle cx="${x}" cy="${y}" r="${isSel ? 6.5 : 5}" fill="${isSel ? 'var(--md-primary)' : 'var(--md-surface-container-lowest)'}" stroke="var(--md-primary)" stroke-width="2.5" style="cursor:grab;"/>`);
    const tier = idx % 3;
    const offsetY = tier === 0 ? -11 : (tier === 1 ? 17 : -24);
    const labelY = Math.min(H - pad.b - 6, Math.max(pad.t + 12, y + offsetY));
    const labelX = Math.min(W - pad.r - 24, Math.max(pad.l + 24, x));
    parts.push(`<text x="${labelX}" y="${labelY}" text-anchor="middle" fill="${isSel ? 'var(--md-primary)' : 'var(--md-on-surface)'}" font-size="${isSel ? 11.5 : 10.5}" font-weight="${isSel ? 700 : 600}">${(r.temp / 10).toFixed(1)}℃/${(r.curr / 1000).toFixed(1)}A</text>`);
  });
  parts.push(`</g>`);

  if (hasLiveT) {
    if (chartLiveT < minT) {
      parts.push(`<line x1="${pad.l + 1}" y1="${pad.t}" x2="${pad.l + 1}" y2="${H - pad.b}" stroke="var(--chg-ok)" stroke-width="2" stroke-dasharray="3,3"/>`);
      parts.push(`<text x="${W - pad.r}" y="${pad.t - 10}" text-anchor="end" fill="var(--chg-ok)" font-size="12.5" font-weight="700">◀ ${liveLblPrefix} ${(chartLiveT / 10).toFixed(1)}℃ (满速档)</text>`);
    } else if (chartLiveT > maxT) {
      parts.push(`<line x1="${W - pad.r - 1}" y1="${pad.t}" x2="${W - pad.r - 1}" y2="${H - pad.b}" stroke="var(--md-error)" stroke-width="2" stroke-dasharray="3,3"/>`);
      parts.push(`<text x="${W - pad.r}" y="${pad.t - 10}" text-anchor="end" fill="var(--md-error)" font-size="12.5" font-weight="700">${liveLblPrefix} ${(chartLiveT / 10).toFixed(1)}℃ ▶</text>`);
    } else {
      parts.push(`<text x="${W - pad.r}" y="${pad.t - 10}" text-anchor="end" fill="var(--chg-ok)" font-size="12.5" font-weight="700">${liveLblPrefix} ${(chartLiveT / 10).toFixed(1)}℃</text>`);
    }
  }

  svg.innerHTML = parts.join('');
}

function chgInitChartDrag() {
  const svg = $('chgCurveSvg');
  if (!svg) return;

  const clientToSvg = (clientX, clientY) => {
    const rect = svg.getBoundingClientRect();
    return {
      x: ((clientX - rect.left) / rect.width) * 460,
      y: ((clientY - rect.top) / rect.height) * 320
    };
  };

  const activePointers = new Map();
  let pinchStartDist = 0;
  let pinchStartScale = 1;
  let isPanning = false;
  let panStartPt = null;
  let panStartCenterT = 0;
  let panStartCenterC = 0;

  svg.addEventListener('pointerdown', (e) => {
    const sec = chgGetActiveSection();
    if (!sec || !sec.rows.length || !chgChartBounds) return;
    activePointers.set(e.pointerId, { x: e.clientX, y: e.clientY });
    try { svg.setPointerCapture(e.pointerId); } catch (_) {}

    if (activePointers.size === 2) {
      chgDraggingIdx = -1;
      isPanning = false;
      const pts = Array.from(activePointers.values());
      pinchStartDist = Math.hypot(pts[0].x - pts[1].x, pts[0].y - pts[1].y);
      pinchStartScale = chgZoomScale;
      e.preventDefault();
      return;
    }

    if (activePointers.size === 1) {
      const pt = clientToSvg(e.clientX, e.clientY);
      const { pad, pw, ph, minT, maxT, minC, maxC } = chgChartBounds;
      const xOf = t => pad.l + ((t - minT) / Math.max(5, maxT - minT)) * pw;
      const yOf = c => pad.t + ph - ((c - minC) / Math.max(500, maxC - minC)) * ph;

      let bestIdx = -1;
      let bestDist = 30;
      sec.rows.forEach((r, idx) => {
        const d = Math.hypot(xOf(r.temp) - pt.x, yOf(r.curr) - pt.y);
        if (d < bestDist) {
          bestDist = d;
          bestIdx = idx;
        }
      });

      if (bestIdx >= 0) {
        chgDraggingIdx = bestIdx;
        isPanning = false;
        chgSelectRow(bestIdx);
        e.preventDefault();
      } else if (chgZoomScale > 1.001) {
        isPanning = true;
        panStartPt = pt;
        panStartCenterT = (minT + maxT) / 2;
        panStartCenterC = (minC + maxC) / 2;
        e.preventDefault();
      }
    }
  });

  svg.addEventListener('pointermove', (e) => {
    if (!activePointers.has(e.pointerId) || !chgChartBounds) return;
    activePointers.set(e.pointerId, { x: e.clientX, y: e.clientY });

    if (activePointers.size === 2 && pinchStartDist > 10) {
      const pts = Array.from(activePointers.values());
      const dist = Math.hypot(pts[0].x - pts[1].x, pts[0].y - pts[1].y);
      const midSvg = clientToSvg((pts[0].x + pts[1].x) / 2, (pts[0].y + pts[1].y) / 2);
      const { pad, pw, ph, minT, maxT, minC, maxC } = chgChartBounds;
      const anchorT = minT + Math.max(0, Math.min(1, (midSvg.x - pad.l) / pw)) * (maxT - minT);
      const anchorC = minC + Math.max(0, Math.min(1, (pad.t + ph - midSvg.y) / ph)) * (maxC - minC);
      const targetScale = Math.max(1, Math.min(5, pinchStartScale * (dist / pinchStartDist)));
      chgZoomChart(targetScale / chgZoomScale, anchorT, anchorC);
      return;
    }

    if (chgDraggingIdx >= 0) {
      const sec = chgGetActiveSection();
      if (!sec || !sec.rows[chgDraggingIdx]) return;
      const pt = clientToSvg(e.clientX, e.clientY);
      const { pad, pw, ph, minT, maxT, minC, maxC } = chgChartBounds;
      const ratioX = Math.max(0, Math.min(1, (pt.x - pad.l) / pw));
      const ratioY = Math.max(0, Math.min(1, (pad.t + ph - pt.y) / ph));
      const newT = Math.max(100, Math.min(800, Math.round((minT + ratioX * (maxT - minT)) / 10) * 10));
      const newC = Math.max(100, Math.min(12000, Math.round((minC + ratioY * (maxC - minC)) / 100) * 100));

      sec.rows[chgDraggingIdx].temp = newT;
      sec.rows[chgDraggingIdx].curr = newC;
      const elT = $(`chg_in_temp_${chgDraggingIdx}`);
      const elC = $(`chg_in_curr_${chgDraggingIdx}`);
      if (elT) elT.value = Math.round(newT / 10);
      if (elC) elC.value = newC;
      chgMarkDirty(true);
      chgRenderChart();
    } else if (isPanning && panStartPt) {
      const pt = clientToSvg(e.clientX, e.clientY);
      const { pw, ph, minT, maxT, minC, maxC } = chgChartBounds;
      const dT = ((pt.x - panStartPt.x) / pw) * (maxT - minT);
      const dC = ((pt.y - panStartPt.y) / ph) * (maxC - minC);
      chgZoomCenterT = panStartCenterT - dT;
      chgZoomCenterC = panStartCenterC + dC;
      chgRenderChart();
    }
  });

  const endPointer = (e) => {
    activePointers.delete(e.pointerId);
    if (activePointers.size < 2) pinchStartDist = 0;
    if (activePointers.size === 0) {
      if (chgDraggingIdx >= 0) chgSnapshotCurveBase(true);
      chgDraggingIdx = -1;
      isPanning = false;
    }
  };
  svg.addEventListener('pointerup', endPointer);
  svg.addEventListener('pointercancel', endPointer);
}

function chgSortActiveRows() {
  const sec = chgGetActiveSection();
  if (!sec || sec.rows.length <= 1) return;
  sec.rows.sort((a, b) => a.temp - b.temp);
  chgMarkDirty(true);
  chgRenderChart();
  chgRenderNodePanel();
  toast('已按温度升序排列');
}

function chgRenderNodePanel() {
  const panel = $('chgNodePanel');
  if (!panel) return;
  const sec = chgGetActiveSection();
  if (!sec) {
    panel.innerHTML = '';
    return;
  }

  const isCpProto = (sec.name === 'SVOOC' || sec.name === 'VOOC' || sec.name === 'PPS' || sec.name === 'UFCS');
  panel.innerHTML = `
    <div class="node-panel-head">
      <span>${sec.name} 温控列表 (${sec.rows.length} 档)</span>
      <div style="display:flex;gap:6px;">
        <button class="sm" onclick="chgSortActiveRows()">排序</button>
        <button class="sm tonal-primary" onclick="chgAddProtoRow()">+ 加一档</button>
      </div>
    </div>
    <div class="chg-lvl-hdr">
      <span>#</span>
      <span>温度 (℃)</span>
      <span>${isCpProto ? '输入限流 (mA)' : '限流 (mA)'}</span>
      <span>滞回</span>
      <span></span>
    </div>
    <div>
      ${sec.rows.map((r, idx) => `
        <div class="chg-lvl-row ${idx === chgSelectedIdx ? 'active-lvl' : ''}" onclick="chgSelectRow(${idx})">
          <div class="chg-idx">${idx + 1}</div>
          <div class="stepper">
            <button class="step-btn" onclick="event.stopPropagation();chgStepRow(${idx},'temp',-10)">-</button>
            <input class="step-in" id="chg_in_temp_${idx}" type="number" step="1" min="10" max="80" value="${Math.round(r.temp / 10)}" oninput="chgUpdateRow(${idx},'temp',this.value)" onchange="chgCommitRow(${idx},'temp',this)">
            <button class="step-btn" onclick="event.stopPropagation();chgStepRow(${idx},'temp',10)">+</button>
          </div>
          <div class="stepper">
            <button class="step-btn" onclick="event.stopPropagation();chgStepRow(${idx},'curr',-500)">-</button>
            <input class="step-in" id="chg_in_curr_${idx}" type="number" step="100" min="100" max="12000" value="${r.curr}" oninput="chgUpdateRow(${idx},'curr',this.value)" onchange="chgCommitRow(${idx},'curr',this)">
            <button class="step-btn" onclick="event.stopPropagation();chgStepRow(${idx},'curr',500)">+</button>
          </div>
          <input class="chg-hyst-in" id="chg_in_hyst_${idx}" type="number" step="1" min="0" max="150" value="${r.hyst}" oninput="chgUpdateRow(${idx},'hyst',this.value)" onchange="chgCommitRow(${idx},'hyst',this)" title="滞回 (0.1℃)">
          <button class="chg-del-btn" onclick="event.stopPropagation();chgDelProtoRow(${idx})" title="删除该档">
            <svg viewBox="0 0 24 24"><path d="M19 6.41L17.59 5 12 10.59 6.41 5 5 6.41 10.59 12 5 17.59 6.41 19 12 13.41 17.59 19 19 17.59 13.41 12z"/></svg>
          </button>
        </div>
      `).join('')}
    </div>
  `;
}

function chgStepRow(idx, field, delta) {
  const sec = chgGetActiveSection();
  if (!sec || !sec.rows[idx]) return;
  chgSelectedIdx = idx;
  if (field === 'temp') {
    sec.rows[idx].temp = Math.max(100, Math.min(800, sec.rows[idx].temp + delta));
    const el = $(`chg_in_temp_${idx}`);
    if (el) el.value = Math.round(sec.rows[idx].temp / 10);
  } else if (field === 'curr') {
    sec.rows[idx].curr = Math.max(100, Math.min(12000, sec.rows[idx].curr + delta));
    const el = $(`chg_in_curr_${idx}`);
    if (el) el.value = sec.rows[idx].curr;
  }
  chgMarkDirty(true);
  chgRenderChart();
}

function chgUpdateRow(idx, field, raw) {
  const sec = chgGetActiveSection();
  if (!sec || !sec.rows[idx]) return;
  const trimmed = String(raw).trim();
  if (trimmed === '' || trimmed === '-' || trimmed === '.') return;
  const val = Number(trimmed);
  if (!Number.isFinite(val)) return;
  if (field === 'temp') {
    sec.rows[idx].temp = Math.max(100, Math.min(800, Math.round(val) * 10));
  } else if (field === 'curr') {
    sec.rows[idx].curr = Math.max(100, Math.min(12000, Math.round(val)));
  } else if (field === 'hyst') {
    sec.rows[idx].hyst = Math.max(0, Math.min(150, Math.round(val)));
  }
  chgMarkDirty(true);
  chgSnapshotCurveBase(true);
  chgRenderChart();
}

function chgCommitRow(idx, field, inputEl) {
  const sec = chgGetActiveSection();
  if (!sec || !sec.rows[idx] || !inputEl) return;
  if (field === 'temp') inputEl.value = Math.round(sec.rows[idx].temp / 10);
  else if (field === 'curr') inputEl.value = sec.rows[idx].curr;
  else if (field === 'hyst') inputEl.value = sec.rows[idx].hyst;
}

function chgAddProtoRow() {
  const sec = chgGetActiveSection();
  if (!sec) return;
  const last = sec.rows[sec.rows.length - 1] || { temp: 380, curr: 3000, hyst: 4 };
  sec.rows.push({ temp: Math.min(800, last.temp + 10), curr: Math.max(500, last.curr - 500), hyst: last.hyst });
  chgSelectedIdx = sec.rows.length - 1;
  chgMarkDirty(true);
  chgSnapshotCurveBase(true);
  chgRenderProtoBar();
  chgRenderChart();
  chgRenderNodePanel();
}

function chgDelProtoRow(idx) {
  const sec = chgGetActiveSection();
  if (!sec || sec.rows.length <= 1) {
    toast('至少保留 1 个温控档位');
    return;
  }
  sec.rows.splice(idx, 1);
  if (chgSelectedIdx >= sec.rows.length) chgSelectedIdx = sec.rows.length - 1;
  chgMarkDirty(true);
  chgSnapshotCurveBase(true);
  chgRenderProtoBar();
  chgRenderChart();
  chgRenderNodePanel();
}

let chgCurveBaseMap = {};
let chgFactoryCache = {};

function chgParseSectionsOnly(text) {
  const lines = text.replace(/\r\n/g, '\n').split('\n');
  const map = {};
  let cur = null;
  for (const line of lines) {
    const t = line.trim();
    if (t.endsWith('_THERMAL_CONTROL_START')) {
      cur = { name: t.replace('_THERMAL_CONTROL_START', ''), rows: [] };
    } else if (t.endsWith('_THERMAL_CONTROL_END') && cur) {
      map[cur.name] = cur.rows;
      cur = null;
    } else if (cur && /^\d+\s*,\s*\d+\s*,\s*\d+$/.test(t)) {
      const p = t.split(',').map(x => Number(x.trim()));
      cur.rows.push({ temp: p[0], curr: p[1], hyst: p[2] });
    }
  }
  return map;
}

async function chgEnsureFactoryCache(name) {
  if (chgFactoryCache[name]) return chgFactoryCache[name];
  try {
    const out = await chgKsuExec(`sh "${CHG_CTL}" read "${name}" "factory"`);
    const nl = out.indexOf('\n');
    const body = nl >= 0 ? out.slice(nl + 1) : out;
    chgFactoryCache[name] = chgParseSectionsOnly(body);
  } catch (_) {
    chgFactoryCache[name] = {};
  }
  return chgFactoryCache[name];
}

function chgCanUseFactoryBase(curRows, facRows) {
  return !!(curRows && facRows && curRows.length === facRows.length && curRows.length >= 3);
}

function chgScaleFactoryBase(curRows, facRows) {
  const n = curRows.length;
  const facHead = facRows[0].curr;
  const facTail = facRows[n - 1].curr;
  const facSpan = facHead - facTail;
  const curHead = curRows[0].curr;
  const curTail = curRows[n - 1].curr;
  const curSpan = curHead - curTail;
  if (facSpan === 0 || (facHead === curHead && facTail === curTail)) {
    return facRows.map(r => ({ temp: r.temp, curr: r.curr, hyst: r.hyst }));
  }
  return facRows.map((r, i) => {
    if (i === 0) return { temp: curRows[0].temp, curr: curHead, hyst: curRows[0].hyst };
    if (i === n - 1) return { temp: curRows[n - 1].temp, curr: curTail, hyst: curRows[n - 1].hyst };
    const ratio = (r.curr - facTail) / facSpan;
    const scaled = Math.round((curTail + ratio * curSpan) / 10) * 10;
    return { temp: curRows[i].temp, curr: scaled, hyst: curRows[i].hyst };
  });
}

function chgEstimateCurvature(curRows, baseRows) {
  if (!curRows || !baseRows || curRows.length !== baseRows.length || curRows.length < 3) return 0;
  const n = curRows.length;
  const headC = baseRows[0].curr;
  const tailC = baseRows[n - 1].curr;
  const span = headC - tailC;
  if (span === 0) return 0;
  let allSame = true;
  const vals = [];
  for (let i = 1; i < n - 1; i++) {
    if (Math.abs(curRows[i].curr - baseRows[i].curr) > 5) allSame = false;
    const yf = (baseRows[i].curr - tailC) / span;
    const yc = (curRows[i].curr - tailC) / span;
    if (yf > 0.02 && yf < 0.98 && yc > 0.005 && yc < 0.995) {
      const gamma = Math.log(yc) / Math.log(yf);
      if (Number.isFinite(gamma) && gamma > 0) {
        vals.push(-50 * Math.log2(gamma));
      }
    }
  }
  if (allSame || !vals.length) return 0;
  const avg = vals.reduce((a, b) => a + b, 0) / vals.length;
  return Math.max(-100, Math.min(100, Math.round(avg / 5) * 5));
}

function chgSetCurveSliderUi(v) {
  const sl = $('chgCurveSlider');
  if (sl) sl.value = v;
  const lbl = $('chgCurveValLabel');
  if (lbl) {
    lbl.textContent = v === 0 ? '0% (基准)' : (v > 0 ? `+${v}% (外凸提速)` : `${v}% (内凹低温)`);
  }
}

function chgSyncCurveSliderFromActive() {
  const sec = chgGetActiveSection();
  if (!sec) {
    chgSetCurveSliderUi(0);
    return;
  }
  const baseRows = chgCurveBaseMap[sec.name];
  const v = chgEstimateCurvature(sec.rows, baseRows);
  chgSetCurveSliderUi(v);
}

function chgSnapshotCurveBase(resetSlider = true, preferFactory = false) {
  const facMap = preferFactory ? (chgFactoryCache[chgCurrentFile] || {}) : {};
  chgCurveBaseMap = {};
  for (const sec of chgParsedSections) {
    const facRows = facMap[sec.name];
    if (preferFactory && chgCanUseFactoryBase(sec.rows, facRows)) {
      chgCurveBaseMap[sec.name] = chgScaleFactoryBase(sec.rows, facRows);
    } else {
      chgCurveBaseMap[sec.name] = sec.rows.map(r => ({ temp: r.temp, curr: r.curr, hyst: r.hyst }));
    }
  }
  if (resetSlider) {
    chgSetCurveSliderUi(0);
  } else {
    chgSyncCurveSliderFromActive();
  }
}

function chgApplyCurvatureToSection(sec, baseRows, v) {
  if (!sec || !baseRows) return;
  if (baseRows.length < 3 || v === 0) {
    sec.rows = baseRows.map(r => ({ temp: r.temp, curr: r.curr, hyst: r.hyst }));
    return;
  }
  const head = baseRows[0];
  const tail = baseRows[baseRows.length - 1];
  const span = head.curr - tail.curr;
  if (span === 0) {
    sec.rows = baseRows.map(r => ({ temp: r.temp, curr: r.curr, hyst: r.hyst }));
    return;
  }
  const gamma = Math.pow(2, -v / 50);
  const minC = Math.min(head.curr, tail.curr);
  const maxC = Math.max(head.curr, tail.curr);
  sec.rows = baseRows.map((r, i) => {
    if (i === 0 || i === baseRows.length - 1) {
      return { temp: r.temp, curr: r.curr, hyst: r.hyst };
    }
    const y = Math.max(0, Math.min(1, (r.curr - tail.curr) / span));
    const yNew = Math.pow(y, gamma);
    const newCurr = Math.max(minC, Math.min(maxC, Math.round((tail.curr + yNew * span) / 10) * 10));
    return { temp: r.temp, curr: newCurr, hyst: r.hyst };
  });
}

function chgOnCurveSlider(val) {
  const v = Number(val) || 0;
  chgSetCurveSliderUi(v);
  const allProto = $('chgCurveAllProto') ? $('chgCurveAllProto').checked : false;
  const targets = allProto ? chgParsedSections : [chgGetActiveSection()].filter(Boolean);
  for (const sec of targets) {
    chgApplyCurvatureToSection(sec, chgCurveBaseMap[sec.name], v);
  }
  chgMarkDirty(true);
  chgRenderChart();
  chgRenderNodePanel();
}

function chgOnCurveScopeChange() {
  const allProto = $('chgCurveAllProto') ? $('chgCurveAllProto').checked : false;
  const sl = $('chgCurveSlider');
  const v = sl ? Number(sl.value) || 0 : 0;
  if (allProto && v !== 0) {
    chgOnCurveSlider(v);
  }
}

function chgSyncRawFromUi(silent = false) {
  const ed = $('chgRawEditor');
  if (!ed) return;
  ed.value = chgSerializeVisualToText();
  const title = $('chgRawCardTitle');
  if (title) title.textContent = `充电曲线源码编辑 (${chgCurrentFile})`;
  if (!silent) toast('已从充电曲线同步源码');
}

function chgApplyRawToUi() {
  const ed = $('chgRawEditor');
  if (!ed) return;
  chgParseConfigText(ed.value);
  chgSnapshotCurveBase(false, true);
  chgRenderProtoBar();
  chgRenderChart();
  chgRenderNodePanel();
  chgMarkDirty(true);
  toast('已将源码应用至充电曲线界面');
}

function chgUpdateSourceBtns() {
  const c = $('chgBtnSrcCurrent');
  const f = $('chgBtnSrcFactory');
  const isLiveCustom = chgSourceType === 'custom';
  if (c) {
    c.classList.toggle('active', chgSourceMode === 'current');
    c.classList.toggle('live-on', isLiveCustom);
  }
  if (f) {
    f.classList.toggle('active', chgSourceMode === 'factory');
    f.classList.toggle('live-on', !isLiveCustom);
  }
}

async function chgReloadSource(mode) {
  if (mode === chgSourceMode && !chgIsDirty) return;
  if (chgIsDirty && !confirm('当前有未保存的修改，切换配置源将丢失修改，确定切换吗？')) {
    return;
  }
  await chgLoadFile(chgCurrentFile, mode);
  toast(mode === 'factory' ? '已载入原厂基准配置（保存后将覆盖自定义）' : '已切换至当前自定义配置');
}

async function chgLoadFile(name, mode = chgSourceMode) {
  chgCurrentFile = name || 'charging_hyper_mode_config.txt';
  chgSourceMode = mode === 'factory' ? 'factory' : 'current';
  chgUpdateSourceBtns();
  const isHyper = chgCurrentFile === 'charging_hyper_mode_config.txt';
  if ($('chgModeSlider')) $('chgModeSlider').setAttribute('data-mode', isHyper ? 'hyper' : 'default');
  if ($('chgTabHyper')) $('chgTabHyper').classList.toggle('active', isHyper);
  if ($('chgTabDefault')) $('chgTabDefault').classList.toggle('active', !isHyper);
  try {
    const out = await chgKsuExec(`sh "${CHG_CTL}" read "${chgCurrentFile}" "${chgSourceMode}"`);
    const firstNl = out.indexOf('\n');
    const head = firstNl >= 0 ? out.slice(0, firstNl).trim() : '';
    const body = firstNl >= 0 ? out.slice(firstNl + 1) : out;
    if (head === 'SOURCE:factory') chgSourceType = 'factory';
    else if (head === 'SOURCE:custom') chgSourceType = 'custom';
    else chgSourceType = 'official';
    chgMarkDirty(false);
    chgParseConfigText(body);
    if (!chgActiveProto || !chgParsedSections.some(s => s.name === chgActiveProto)) {
      const svSec = chgParsedSections.find(s => s.name === 'SVOOC') || chgParsedSections[0];
      if (svSec) chgActiveProto = svSec.name;
    }
    const ed = $('chgRawEditor');
    if (ed) ed.value = body;
    const title = $('chgRawCardTitle');
    if (title) title.textContent = `充电曲线源码编辑 (${chgCurrentFile})`;

    if (chgSourceMode === 'factory' || chgSourceType === 'official') {
      chgFactoryCache[name] = chgParseSectionsOnly(body);
      chgSnapshotCurveBase(false, true);
      chgRenderProtoBar();
      chgRenderChart();
      chgRenderNodePanel();
    } else {
      chgSnapshotCurveBase(false, !!chgFactoryCache[name]);
      chgRenderProtoBar();
      chgRenderChart();
      chgRenderNodePanel();
      if (!chgFactoryCache[name]) {
        chgEnsureFactoryCache(name).then(() => {
          if (chgCurrentFile === name && !chgIsDirty) {
            chgSnapshotCurveBase(false, true);
          }
        });
      }
    }
  } catch (e) {
    toast('充电配置读取失败: ' + e.message);
  }
}

function chgSwitchFile(name) {
  if (name === chgCurrentFile) return;
  if (chgIsDirty && !confirm('当前有未保存的修改，切换模式将丢失修改，确定切换吗？')) {
    return;
  }
  chgLoadFile(name, chgSourceMode);
}

async function chgDoInject() {
  if (chgIsBusy) return;
  chgSetBusy(true);
  try {
    const out = await chgKsuExec(`sh "${CHG_CTL}" inject`);
    toast(out.trim() || '注入成功');
    await chgRefreshStatus();
  } catch (e) {
    toast('注入失败: ' + e.message);
  } finally {
    chgSetBusy(false);
  }
}

async function chgToggleEnable(checked) {
  if (chgIsBusy) return;
  chgSetBusy(true);
  try {
    const cmd = checked ? 'enable' : 'disable';
    const out = await chgKsuExec(`sh "${CHG_CTL}" ${cmd}`);
    toast(checked ? '已开启并注入充电曲线 Hook' : '已关闭注入并重载充电服务');
    if (out && out.includes('ERR:')) toast(out.trim());
  } catch (e) {
    toast((checked ? '开启注入失败: ' : '关闭注入失败: ') + e.message);
  } finally {
    chgSetBusy(false);
    await chgRefreshStatus();
  }
}

async function mtkChgToggle(checked) {
  if (chgIsBusy) return;
  chgSetBusy(true);
  try {
    const cmd = checked ? 'mtk_disable' : 'mtk_enable';
    const out = await chgKsuExec(`sh "${CHG_CTL}" ${cmd}`);
    if (out && out.includes('ERR:')) {
      toast(out.trim());
    } else {
      toast(checked ? '已劫持 thermal_core 并关闭 MTK 充电温控' : '已恢复 MTK 原厂充电温控');
    }
  } catch (e) {
    toast((checked ? '关闭 MTK 充电温控失败: ' : '恢复 MTK 充电温控失败: ') + e.message);
  } finally {
    chgSetBusy(false);
    await chgRefreshStatus();
  }
}

async function votableToggleCooldown(checked) {
  if (chgIsBusy) return;
  chgSetBusy(true);
  try {
    const cmd = checked ? 'votable_cooldown_off' : 'votable_cooldown_on';
    const out = await chgKsuExec(`sh "${CHG_CTL}" ${cmd}`);
    if (out && out.includes('ERR:')) {
      toast(out.trim());
    } else {
      toast(checked ? '已强锁 COOL_DOWN 投票器为 0' : '已解除 COOL_DOWN 投票器强锁');
    }
  } catch (e) {
    toast('操作失败: ' + e.message);
  } finally {
    chgSetBusy(false);
    await chgRefreshStatus();
  }
}

async function votableApplyCurr() {
  if (chgIsBusy) return;
  const vname = $('votableCurrSelect')?.value || 'VOOC_CURR';
  const vval = parseInt($('votableCurrInput')?.value, 10);
  if (isNaN(vval) || vval < 100 || vval > 20000) {
    toast('请输入有效的电流值 (100~20000 mA)');
    return;
  }
  chgSetBusy(true);
  try {
    const out = await chgKsuExec(`sh "${CHG_CTL}" votable_curr_set "${vname}" "${vval}"`);
    toast(out.includes('ERR:') ? out.trim() : `已强控 ${vname} = ${vval}`);
  } catch (e) {
    toast('强控失败: ' + e.message);
  } finally {
    chgSetBusy(false);
    await chgRefreshStatus();
  }
}

async function votableClearCurr() {
  if (chgIsBusy) return;
  chgSetBusy(true);
  try {
    const out = await chgKsuExec(`sh "${CHG_CTL}" votable_curr_off`);
    toast(out.includes('ERR:') ? out.trim() : '已解除电流投票强控');
  } catch (e) {
    toast('解除失败: ' + e.message);
  } finally {
    chgSetBusy(false);
    await chgRefreshStatus();
  }
}

let _svTuneUserEditing = false;

/* 内核侧这 5 个参数统一以 0.1 单位整数存储（15 = 1.5°C / 1.5°C·min⁻¹）。
   显示与保存都必须无损往返，禁止再出现 round(x/10) + max(1,·) 这类有损取整，
   否则 4(0.4°C) 会被显示成 1 并回写成 10，造成静默漂移。 */
function svDeciToStr(deci) {
  const n = Number(deci);
  if (!Number.isFinite(n)) return '';
  return String(Math.round(n) / 10);
}

/* 读取 input 并转成 0.1 单位整数；空值/非法值返回 NaN 交给上层提示，绝不静默替换默认值 */
function svReadDeci(id, fallback) {
  const raw = $(id)?.value;
  if (raw === undefined || raw === null || String(raw).trim() === '') {
    return (fallback === undefined) ? NaN : fallback;
  }
  const n = parseFloat(raw);
  if (!Number.isFinite(n)) return (fallback === undefined) ? NaN : fallback;
  return Math.round(n * 10);
}

function svSyncCutoffSlider(sliderId, inputId, val, fromSlider) {
  _svTuneUserEditing = true;
  const sl = $(sliderId);
  const inp = $(inputId);
  if (fromSlider) {
    if (inp) inp.value = String(val);
  } else {
    const n = parseFloat(val);
    if (sl && Number.isFinite(n)) {
      const mn = parseFloat(sl.min);
      const mx = parseFloat(sl.max);
      if (n >= mn && n <= mx) sl.value = String(n);
    }
  }
  chgMarkPending();
}

function svSetCtrlMode(mode, userAction) {
  const m = Number(mode) === 0 ? 0 : 1;
  const sel = $('svCtrlModeSelect');
  if (sel) sel.value = String(m);
  const btnFas = $('svBtnModeFas');
  const btnCurve = $('svBtnModeCurve');
  if (btnFas) btnFas.classList.toggle('active', m === 1);
  if (btnCurve) btnCurve.classList.toggle('active', m === 0);
  const fasBox = $('svFasBox');
  const probeBox = $('svProbeBox');
  if (fasBox) fasBox.style.display = m === 1 ? 'flex' : 'none';
  if (probeBox) probeBox.style.display = m === 0 ? 'flex' : 'none';
  if (userAction) {
    _svTuneUserEditing = true;
    chgMarkPending();
  }
}

function svOnModeChange() {
  const sel = $('svCtrlModeSelect');
  svSetCtrlMode(sel ? sel.value : 1, false);
}

function svSetPidProfile(prof, userAction) {
  const p = Math.max(0, Math.min(2, Number(prof) || 0));
  const inp = $('svPidProfileSelect');
  if (inp) inp.value = String(p);
  for (let i = 0; i <= 2; i++) {
    const b = $('svBtnProf' + i);
    if (b) b.classList.toggle('active', i === p);
  }
  if (userAction) {
    _svTuneUserEditing = true;
    chgMarkPending();
  }
}

const SV_PROTO_SHORT_LABELS = ['协议: 原厂', '禁用 UFCS', '仅 SVOOC', '仅 PPS', '仅 UFCS'];

function svToggleProtoMenu(ev) {
  if (ev) ev.stopPropagation();
  const dd = $('svProtoDd');
  if (dd) dd.classList.toggle('open');
}

document.addEventListener('click', (ev) => {
  const dd = $('svProtoDd');
  if (dd && dd.classList.contains('open') && !dd.contains(ev.target)) {
    dd.classList.remove('open');
  }
});

function svSetProtoMode(mode, userAction) {
  const m = Math.max(0, Math.min(4, Number(mode) || 0));
  const inp = $('svProtoModeSelect');
  if (inp) inp.value = String(m);
  for (let i = 0; i <= 4; i++) {
    const b = $('svBtnProto' + i);
    if (b) b.classList.toggle('active', i === m);
  }
  const lbl = $('svProtoDdLabel');
  if (lbl) lbl.textContent = SV_PROTO_SHORT_LABELS[m] || '协议: 原厂';
  const btn = $('svProtoDdBtn');
  if (btn) btn.classList.toggle('is-custom', m !== 0);
  const dd = $('svProtoDd');
  if (dd) dd.classList.remove('open');
  if (userAction) {
    _svTuneUserEditing = true;
    chgMarkPending();
  }
}

async function svoocTuneToggle(checked) {
  await svoocTuneApply(checked ? 1 : 0);
}

async function svoocTuneApplyCore(forceEnable, silent) {
  const sw = $('svoocTuneSwitch');
  const en = (typeof forceEnable === 'number') ? forceEnable : (sw && sw.checked ? 1 : 0);
  const steps = ($('svStepsInput')?.value || '').trim();
  const hold = parseInt($('svHoldInput')?.value, 10);
  const hyst = svReadDeci('svHystInput');
  const slope = svReadDeci('svSlopeInput');
  const safeT = svReadDeci('svSafeTempInput');
  const battT = svReadDeci('svBattTempInput');
  const coolHyst = $('svCoolHystInput') ? svReadDeci('svCoolHystInput') : 15;
  const stopSoc = parseInt($('svStopSocInput')?.value, 10);
  const apMax = svReadDeci('svApMaxInput');
  const bypassLed = $('svBypassLedSwitch')?.checked ? 1 : 0;
  const bypassSmart = $('svBypassSmartSwitch') ? ($('svBypassSmartSwitch').checked ? 1 : 0) : 1;
  const bypassFull = $('svBypassFullSwitch') ? ($('svBypassFullSwitch').checked ? 1 : 0) : 1;
  const debugLog = $('svDebugLogSwitch') ? ($('svDebugLogSwitch').checked ? 1 : 0) : 1;
  const ctrlMode = $('svCtrlModeSelect') ? (parseInt($('svCtrlModeSelect').value, 10) === 0 ? 0 : 1) : 1;
  const targetT = $('svTargetTempInput') ? svReadDeci('svTargetTempInput') : 425;
  const pidProf = $('svPidProfileSelect') ? parseInt($('svPidProfileSelect').value, 10) : 1;
  const protoMode = $('svProtoModeSelect') ? parseInt($('svProtoModeSelect').value, 10) : 0;

  if (!/^[0-9:,]+$/.test(steps)) {
    throw new Error('阶梯格式错误（壳温单位 0.1°C），示例: 405:22,415:18,425:15,435:12');
  }
  if ([hold, hyst, slope, safeT, battT, coolHyst, stopSoc, apMax, targetT, pidProf, protoMode].some(v => isNaN(v))) {
    throw new Error('请填写完整的安全截止参数');
  }
  // 与内核 clamp 边界保持一致，超界直接拦下而不是让它静默截断后与 UI 显示不一致
  const svRangeErrs = [];
  if (hyst < 1 || hyst > 30) svRangeErrs.push(`升档降温滞回需在 0.1~3.0°C (当前 ${svDeciToStr(hyst)})`);
  if (slope < 1 || slope > 100) svRangeErrs.push(`前瞻最大温升需在 0.1~10.0°C/分 (当前 ${svDeciToStr(slope)})`);
  if (safeT < 350 || safeT > 500) svRangeErrs.push(`壳温退回红线需在 35.0~50.0°C (当前 ${svDeciToStr(safeT)})`);
  if (battT < 380 || battT > 520) svRangeErrs.push(`电芯退回红线需在 38.0~52.0°C (当前 ${svDeciToStr(battT)})`);
  if (coolHyst < 0 || coolHyst > 100) svRangeErrs.push(`过温冷却回差需在 0.0~10.0°C (当前 ${svDeciToStr(coolHyst)})`);
  if (targetT < 350 || targetT > 470) svRangeErrs.push(`目标稳态温度需在 35.0~47.0°C (当前 ${svDeciToStr(targetT)})`);
  if (targetT > safeT - 5) svRangeErrs.push(`目标稳态温度需至少低于壳温截止红线 0.5°C`);
  if (pidProf < 0 || pidProf > 2) svRangeErrs.push(`闭环阻尼档位非法 (${pidProf})`);
  if (protoMode < 0 || protoMode > 4) svRangeErrs.push(`快充协议模式非法 (${protoMode})`);
  if (hold < 2 || hold > 120) svRangeErrs.push(`升档稳态等待需在 2~120 秒 (当前 ${hold})`);
  if (stopSoc < 1 || stopSoc > 100) svRangeErrs.push(`高电量退回需在 1~100% (当前 ${stopSoc})`);
  if (apMax !== 0 && (apMax < 450 || apMax > 750)) svRangeErrs.push(`主板温区放行上限需为 0(关闭) 或 45.0~75.0°C (当前 ${svDeciToStr(apMax)})`);
  if (svRangeErrs.length) {
    throw new Error(svRangeErrs.join('；'));
  }
  const out = await chgKsuExec(
    `sh "${CHG_CTL}" svooc_tune_apply ${en} "${steps}" ${hold} ${hyst} ${slope} ${safeT} ${battT} ${stopSoc} ${apMax} ${bypassLed} ${bypassSmart} ${bypassFull} ${coolHyst} ${ctrlMode} ${targetT} ${pidProf} ${protoMode} ${debugLog}`
  );
  _svTuneUserEditing = false;
  if (out && out.includes('ERR:')) {
    throw new Error(out.trim());
  }
  if (!silent) {
    const modeLabel = ctrlMode === 1 ? `FAS闭环(目标=${svDeciToStr(targetT)}°C)` : '曲线直控';
    const protoNames = ['原厂', '禁用UFCS', '仅SVOOC', '仅PPS', '仅UFCS'];
    const protoTag = protoMode > 0 ? `, 协议=${protoNames[protoMode] || protoMode}` : '';
    toast(`SVOOC 内核控温已热加载 (启用=${en}, 模式=${modeLabel}${protoTag})`);
  }
}

async function svoocTuneApply(forceEnable) {
  if (chgIsBusy) return;
  chgSetBusy(true);
  try {
    await svoocTuneApplyCore(forceEnable, false);
  } catch (e) {
    toast('热加载失败: ' + e.message);
  } finally {
    chgSetBusy(false);
    await chgRefreshStatus();
  }
}

let _otherFpsgoTempSupported = false;

async function otherRefreshStatus() {
  chgRefreshStatus();
  try {
    const out = await chgKsuExec(`sh "${CHG_CTL}" other_status`);
    const s = JSON.parse(out.trim());
    _otherFpsgoTempSupported = !!s.fpsgo_temp_supported;

    const clBadge = $('cpulimitBadge');
    const clSub = $('cpulimitSub');
    const clSw = $('otherCpulimitSwitch');
    if (clSw) clSw.checked = !!s.cpulimit_disabled;
    if (clBadge) {
      clBadge.textContent = s.cpulimit_disabled ? '已关闭限频' : '原厂启用';
      clBadge.style.backgroundColor = s.cpulimit_disabled ? 'var(--md-primary-container)' : 'var(--md-surface-container-highest)';
      clBadge.style.color = s.cpulimit_disabled ? 'var(--md-on-primary-container)' : 'var(--md-on-surface-variant)';
    }
    if (clSub) {
      const pText = s.cpulimit_prop ? s.cpulimit_prop : '未设置';
      const nText = s.cpulimit_node_supported ? `disable_cpufreq_limit=${s.cpulimit_node_val}` : '无内核节点';
      clSub.textContent = `${nText} · prop=${pText}`;
    }

    const badge = $('fpsgoStatusBadge');
    const box = $('fpsgoTempCtrlBox');
    if (badge) {
      if (_otherFpsgoTempSupported) {
        badge.textContent = s.fpsgo_saved ? '自定义持久化中' : '内核已开放';
        badge.style.backgroundColor = s.fpsgo_saved ? 'var(--md-primary-container)' : 'var(--md-surface-container-highest)';
        badge.style.color = s.fpsgo_saved ? 'var(--md-on-primary-container)' : 'var(--md-on-surface-variant)';
      } else {
        badge.textContent = '内核未开放节点';
        badge.style.backgroundColor = 'var(--md-surface-container-highest)';
        badge.style.color = 'var(--md-on-surface-variant)';
      }
    }
    if (box) {
      box.style.opacity = _otherFpsgoTempSupported ? '1' : '0.45';
      box.style.pointerEvents = _otherFpsgoTempSupported ? '' : 'none';
      if (_otherFpsgoTempSupported) {
        if (s.thrm_temp_th >= 0 && $('inFpsgoThrm')) $('inFpsgoThrm').value = s.thrm_temp_th;
        if (s.limit_temp >= 0 && $('inFpsgoLimit')) $('inFpsgoLimit').value = s.limit_temp;
      }
    }

    const prlCard = $('fpsgoPowerRlCard');
    if (prlCard) {
      if (s.powerrl_supported) {
        prlCard.style.display = '';
        if ($('fpsgoPrlBadge')) $('fpsgoPrlBadge').textContent = s.powerrl_enable > 0 ? '限制激活' : '未激活';
        if ($('fpsgoPrlEn')) $('fpsgoPrlEn').textContent = String(s.powerrl_enable);
        if ($('fpsgoPrlCfreq')) $('fpsgoPrlCfreq').textContent = String(s.limit_cfreq);
        if ($('fpsgoPrlRfreq')) $('fpsgoPrlRfreq').textContent = String(s.limit_rfreq);
      } else {
        prlCard.style.display = 'none';
      }
    }
  } catch (e) {
    if ($('fpsgoStatusBadge')) $('fpsgoStatusBadge').textContent = '读取失败';
  }
}

async function otherToggleCpulimit(checked) {
  try {
    const cmd = checked ? 'other_cpulimit_off' : 'other_cpulimit_on';
    const out = await chgKsuExec(`sh "${CHG_CTL}" ${cmd}`);
    toast(out.includes('ERR:') ? out.trim() : (checked ? '已关闭 cpulimit 限频' : '已恢复 cpulimit 限频'));
    await otherRefreshStatus();
  } catch (e) {
    toast('操作失败: ' + e.message);
  }
}

function otherPresetFpsgo(thrm, lim) {
  if ($('inFpsgoThrm')) $('inFpsgoThrm').value = thrm;
  if ($('inFpsgoLimit')) $('inFpsgoLimit').value = lim;
  otherApplyFpsgo();
}

async function otherApplyFpsgo() {
  if (!_otherFpsgoTempSupported) {
    toast('当前内核未开放 thrm_temp_th / limit_temp 节点');
    return;
  }
  const thrm = parseInt($('inFpsgoThrm')?.value, 10);
  const lim = parseInt($('inFpsgoLimit')?.value, 10);
  if (isNaN(thrm) || isNaN(lim) || thrm < 30000 || lim < 30000) {
    toast('请输入有效的毫摄氏度阈值 (如 85000)');
    return;
  }
  try {
    const out = await chgKsuExec(`sh "${CHG_CTL}" other_apply_fpsgo "${thrm}" "${lim}"`);
    toast(out.includes('ERR:') ? out.trim() : `已应用 FPSGO 温控阈值 (${thrm} / ${lim})`);
    await otherRefreshStatus();
  } catch (e) {
    toast('应用失败: ' + e.message);
  }
}

async function otherResetFpsgo() {
  try {
    const out = await chgKsuExec(`sh "${CHG_CTL}" other_reset_fpsgo`);
    toast(out.trim() || '已清除 FPSGO 持久化配置');
    await otherRefreshStatus();
  } catch (e) {
    toast('清除失败: ' + e.message);
  }
}

let _chgSwitchesDirty = false;

function chgMarkPending() {
  _chgSwitchesDirty = true;
  _svTuneUserEditing = true;
  const fab = $('mainFab');
  if (fab) fab.classList.add('is-dirty');
}

function onSvBypassLedToggle(el) {
  chgMarkPending();
  if (el && el.checked) {
    const chgSw = $('chgEnableSwitch');
    if (chgSw && chgSw.checked) {
      chgSw.checked = false;
      toast('已自动关闭自定义曲线：绕过上层 COOL_DOWN 会旁路 .txt 曲线，由壳温/电芯红线接管（点「部署」生效）', 4200);
    } else {
      toast('开启后将绕过上层 COOL_DOWN，.txt 曲线不再生效（点「部署」生效）', 3600);
    }
  }
}

function onChgEnableToggle(el) {
  chgMarkPending();
  if (el && el.checked) {
    const ledSw = $('svBypassLedSwitch');
    if (ledSw && ledSw.checked) {
      ledSw.checked = false;
      toast('已自动关闭「忽略亮屏与上层限流」：使自定义 .txt 充电曲线生效（点「部署」生效）', 3800);
    }
  }
}

async function sysRefreshCpulimit() {
  try {
    const out = await chgKsuExec(`sh "${CHG_CTL}" other_status`);
    const s = JSON.parse(out.trim());
    const disabled = Boolean(s.cpulimit_disabled);
    const sw = $('sysCpulimitSwitch');
    const badge = $('sysCpulimitBadge');
    const sub = $('sysCpulimitSub');
    if (sw) sw.checked = disabled;
    if (badge) {
      badge.textContent = disabled ? '已禁用' : '未禁用';
      badge.style.backgroundColor = disabled ? 'var(--chg-warn-bg)' : 'var(--md-surface-container-highest)';
      badge.style.color = disabled ? 'var(--chg-warn)' : 'var(--md-on-surface-variant)';
    }
    if (sub) {
      const pText = s.cpulimit_prop ? s.cpulimit_prop : '未设置';
      const nText = s.cpulimit_node_supported ? `disable_cpufreq_limit=${s.cpulimit_node_val}` : '无内核节点';
      sub.textContent = `${nText} · prop=${pText}`;
    }
  } catch (e) {
    if ($('sysCpulimitBadge')) $('sysCpulimitBadge').textContent = '读取失败';
  }
}

async function sysToggleCpulimit(disable) {
  try {
    const cmd = disable ? 'other_cpulimit_off' : 'other_cpulimit_on';
    const out = await chgKsuExec(`sh "${CHG_CTL}" ${cmd}`);
    if (out && out.includes('ERR:')) {
      toast(out.trim());
    } else {
      toast(disable ? '已禁用 cpulimit（注意游戏功耗可能异常升高）' : '已恢复原厂 cpulimit 限频保护');
    }
    await sysRefreshCpulimit();
  } catch (e) {
    toast('操作失败: ' + e.message);
    await sysRefreshCpulimit();
  }
}

async function chgSaveAndReload() {
  if (chgIsBusy || !beginBgTask('paneCharging', '部署充电控制中...')) return;
  for (const sec of chgParsedSections) {
    for (let i = 1; i < sec.rows.length; i++) {
      if (sec.rows[i].temp < sec.rows[i - 1].temp) {
        sec.rows.sort((a, b) => a.temp - b.temp);
        break;
      }
    }
  }
  chgSetBusy(true);
  try {
    const hasValidCurve = Array.isArray(chgParsedSections) &&
      chgParsedSections.some(s => s && Array.isArray(s.rows) && s.rows.length > 0);
    if (hasValidCurve) {
      const text = chgSerializeVisualToText();
      if (!text || !text.trim()) {
        throw new Error('曲线序列化结果为空，已中止写入');
      }
      const b64 = chgToBase64(text);
      await chgKsuExec(`sh "${CHG_CTL}" save "${chgCurrentFile}" "${b64}"`);
    }

    const mtkSw = $('mtkChgDisableSwitch');
    if (mtkSw && !mtkSw.disabled && chgLastStatus && chgLastStatus.mtk_supported) {
      const wantMtkDis = !!mtkSw.checked;
      if (wantMtkDis !== !!chgLastStatus.mtk_chg_disabled) {
        await chgKsuExec(`sh "${CHG_CTL}" ${wantMtkDis ? 'mtk_disable' : 'mtk_enable'}`);
      }
    }

    const svCard = $('svoocTuneCard');
    if (svCard && svCard.style.display !== 'none') {
      let svApplied = true;
      let svErr = '';
      try {
        await svoocTuneApplyCore(undefined, true);
      } catch (e) {
        svApplied = false;
        svErr = e && e.message ? e.message : '参数校验或驱动加载失败';
        logOut('控温参数未应用: ' + svErr);
      }
      toast(svApplied ? '已部署充电曲线与内核控温参数' : `曲线已保存；内核控温未应用: ${svErr}`);
    } else {
      toast('已保存普通充电曲线');
    }

    chgIsDirty = false;
    _chgSwitchesDirty = false;
    _svTuneUserEditing = false;
    await chgLoadFile(chgCurrentFile, 'current');
    await chgRefreshStatus();
  } catch (e) {
    toast('部署失败: ' + e.message);
  } finally {
    chgSetBusy(false);
    endBgTask('paneCharging');
  }
}

async function chgRestoreFile() {
  if (chgIsBusy) return;
  if (!confirm(`确定将 ${chgCurrentFile} 恢复为官方默认配置并重启充电服务吗？`)) return;
  chgSetBusy(true);
  try {
    await chgKsuExec(`sh "${CHG_CTL}" restore "${chgCurrentFile}"`);
    await chgKsuExec(`sh "${CHG_CTL}" reload`);
    toast('已恢复官方配置并重载');
    await chgLoadFile(chgCurrentFile, 'current');
    await chgRefreshStatus();
  } catch (e) {
    toast('恢复失败: ' + e.message);
  } finally {
    chgSetBusy(false);
  }
}

function chgEnsureInit() {
  if (chgInited) return;
  chgInited = true;
  const chk = $('chgChkDualCell');
  if (chk) chk.checked = chgIsDualCell;
  chgInitChartDrag();
  chgLoadFile(chgCurrentFile);
  chgRefreshStatus();
}

function chgStartPolling() {
  if (chgPollTimer) return;
  chgRefreshStatus();
  chgPollTimer = setInterval(chgRefreshStatus, 3000);
}

function openChgTipModal() {
  const m = $('chgTipModal');
  if (m) m.classList.add('open');
}

function closeChgTipModal() {
  const m = $('chgTipModal');
  if (m) m.classList.remove('open');
  try { localStorage.setItem('horae_chg_tip_seen_v1', '1'); } catch (e) {}
}

function chgMaybeShowFirstTip() {
  try {
    if (localStorage.getItem('horae_chg_tip_seen_v1') !== '1') {
      openChgTipModal();
    }
  } catch (e) {
    openChgTipModal();
  }
}

function chgStopPolling() {
  if (chgPollTimer) {
    clearInterval(chgPollTimer);
    chgPollTimer = null;
  }
}

/* ==================== Custom Liquid Glass Wallpaper Engine ==================== */
const LG_WALL_KEY = 'horae_lg_wall_v1';
const LG_WALL_BLUR_KEY = 'horae_lg_wall_blur_v1';
const LG_WALL_DIM_KEY = 'horae_lg_wall_dim_v1';

function lgUpdateWallScrim() {
  const scrim = $('lgWallpaperScrim');
  if (!scrim) return;
  const hasWall = document.body.classList.contains('has-wallpaper');
  if (!hasWall) {
    scrim.style.backgroundColor = 'transparent';
    return;
  }
  const dim = Math.max(0, Math.min(60, parseInt(localStorage.getItem(LG_WALL_DIM_KEY) || '18', 10) || 18));
  const isDark = document.documentElement.getAttribute('data-theme') === 'dark';
  scrim.style.backgroundColor = isDark
    ? `rgba(8, 8, 12, ${(dim / 100).toFixed(2)})`
    : `rgba(245, 245, 247, ${(dim / 100).toFixed(2)})`;
}

const LG_WALL_MODE_KEY = 'horae_lg_wall_mode';
let _lgWallCurMode = 'none';

function lgWallLabel(mode, blur, dim) {
  if (mode === 'system') return `已同步桌面壁纸 · 模糊 ${blur}px · 遮罩 ${dim}%`;
  return `已启用自定义壁纸 · 模糊 ${blur}px · 遮罩 ${dim}%`;
}

function lgApplyWallpaper(dataUrl, mode) {
  const layer = $('lgWallpaperLayer');
  const statusEl = $('lgWallStatus');
  const clearBtn = $('btnLgWallClear');
  const tuning = $('lgWallTuning');
  if (!layer) return;

  const blur = Math.max(0, Math.min(24, parseInt(localStorage.getItem(LG_WALL_BLUR_KEY) || '4', 10) || 4));
  const dim = Math.max(0, Math.min(60, parseInt(localStorage.getItem(LG_WALL_DIM_KEY) || '18', 10) || 18));

  if (dataUrl) {
    _lgWallCurMode = mode || 'custom';
    layer.style.backgroundImage = `url("${dataUrl}")`;
    layer.style.filter = `blur(${blur}px) saturate(118%)`;
    document.body.classList.add('has-wallpaper');
    if (statusEl) statusEl.textContent = lgWallLabel(_lgWallCurMode, blur, dim);
    if (clearBtn) clearBtn.style.display = '';
    if (tuning) tuning.style.display = '';
  } else {
    _lgWallCurMode = 'none';
    layer.style.backgroundImage = '';
    layer.style.filter = '';
    document.body.classList.remove('has-wallpaper');
    if (statusEl) statusEl.textContent = '当前使用默认极光氛围光';
    if (clearBtn) clearBtn.style.display = 'none';
    if (tuning) tuning.style.display = 'none';
  }
  if ($('lgWallBlurSlider')) $('lgWallBlurSlider').value = String(blur);
  if ($('lgWallBlurVal')) $('lgWallBlurVal').textContent = `${blur}px`;
  if ($('lgWallDimSlider')) $('lgWallDimSlider').value = String(dim);
  if ($('lgWallDimVal')) $('lgWallDimVal').textContent = `${dim}%`;
  lgUpdateWallScrim();
}

function lgExtractDominantHue(canvas) {
  const sw = Math.min(48, canvas.width), sh = Math.min(48, canvas.height);
  const tmp = document.createElement('canvas');
  tmp.width = sw; tmp.height = sh;
  tmp.getContext('2d').drawImage(canvas, 0, 0, sw, sh);
  const d = tmp.getContext('2d').getImageData(0, 0, sw, sh).data;
  let sinSum = 0, cosSum = 0, wSum = 0;
  for (let i = 0; i < d.length; i += 4) {
    const r = d[i] / 255, g = d[i + 1] / 255, b = d[i + 2] / 255;
    const max = Math.max(r, g, b), min = Math.min(r, g, b);
    const delta = max - min;
    if (delta < 0.08) continue;
    const l = (max + min) / 2;
    const s = delta / (1 - Math.abs(2 * l - 1));
    let h = 0;
    if (max === r) h = ((g - b) / delta) % 6;
    else if (max === g) h = (b - r) / delta + 2;
    else h = (r - g) / delta + 4;
    h = (h * 60 + 360) % 360;
    const rad = h * Math.PI / 180;
    const wt = s * s * (1 - Math.abs(l - 0.5));
    sinSum += Math.sin(rad) * wt;
    cosSum += Math.cos(rad) * wt;
    wSum += wt;
  }
  if (wSum <= 0) return null;
  return Math.round((Math.atan2(sinSum, cosSum) * 180 / Math.PI + 360) % 360);
}

function lgExtractHueFromUrl(url) {
  const img = new Image();
  img.onload = () => {
    try {
      const c = document.createElement('canvas');
      c.width = 48; c.height = 48;
      c.getContext('2d').drawImage(img, 0, 0, 48, 48);
      const hue = lgExtractDominantHue(c);
      if (hue !== null && typeof setMonetHue === 'function') {
        setMonetHue(hue, '桌面壁纸主色', false);
      }
    } catch (_) {}
  };
  img.src = url;
}

async function lgSyncSystemWallpaper(silent) {
  try {
    const out = (await chgKsuExec(`sh "${CHG_CTL}" sys_wallpaper`)).trim();
    if (out.startsWith('OK:')) {
      const stamp = out.slice(3).trim() || String(Date.now());
      const url = `./assets/sys_wallpaper.img?v=${encodeURIComponent(stamp)}`;
      try {
        localStorage.removeItem(LG_WALL_KEY);
        localStorage.setItem(LG_WALL_MODE_KEY, 'system');
      } catch (_) {}
      lgApplyWallpaper(url, 'system');
      const hasSavedHue = (() => { try { return !!localStorage.getItem('horae_monet_hue'); } catch (_) { return false; } })();
      if (!silent || !hasSavedHue) lgExtractHueFromUrl(url);
      if (!silent && typeof toast === 'function') toast('已同步系统桌面壁纸');
      return true;
    }
    if (!silent && typeof toast === 'function') {
      toast('未检测到系统静态桌面壁纸（动态壁纸不支持）', 3200);
    }
  } catch (e) {
    if (!silent && typeof toast === 'function') {
      toast('同步桌面壁纸失败: ' + (e && e.message ? e.message : e), 3200);
    }
  }
  return false;
}

function lgOnWallpaperFile(input) {
  const file = input && input.files && input.files[0];
  if (!file) return;
  const reader = new FileReader();
  reader.onload = () => {
    const img = new Image();
    img.onload = () => {
      const maxEdge = 1080;
      const scale = Math.min(1, maxEdge / Math.max(img.width, img.height, 1));
      const cw = Math.max(1, Math.round(img.width * scale));
      const ch = Math.max(1, Math.round(img.height * scale));
      const canvas = document.createElement('canvas');
      canvas.width = cw;
      canvas.height = ch;
      canvas.getContext('2d').drawImage(img, 0, 0, cw, ch);
      const dataUrl = canvas.toDataURL('image/jpeg', 0.84);
      try {
        localStorage.setItem(LG_WALL_KEY, dataUrl);
        localStorage.setItem(LG_WALL_MODE_KEY, 'custom');
      } catch (e) {
        const small = canvas.toDataURL('image/jpeg', 0.62);
        try {
          localStorage.setItem(LG_WALL_KEY, small);
          localStorage.setItem(LG_WALL_MODE_KEY, 'custom');
        } catch (_) {}
      }
      lgApplyWallpaper(localStorage.getItem(LG_WALL_KEY) || dataUrl, 'custom');
      const hue = lgExtractDominantHue(canvas);
      if (hue !== null && typeof setMonetHue === 'function') {
        setMonetHue(hue, '壁纸主色', false);
      }
      if (typeof toast === 'function') toast('已应用自定义液态玻璃壁纸并提取主色');
    };
    img.src = reader.result;
  };
  reader.readAsDataURL(file);
  input.value = '';
}

function lgClearWallpaper() {
  try {
    localStorage.removeItem(LG_WALL_KEY);
    localStorage.setItem(LG_WALL_MODE_KEY, 'none');
  } catch (e) {}
  lgApplyWallpaper('', 'none');
  if (typeof toast === 'function') toast('已切换为默认极光氛围背景');
}

function lgSetWallBlur(v) {
  const blur = Math.max(0, Math.min(24, parseInt(v, 10) || 0));
  try { localStorage.setItem(LG_WALL_BLUR_KEY, String(blur)); } catch (e) {}
  const layer = $('lgWallpaperLayer');
  if (layer) layer.style.filter = `blur(${blur}px) saturate(118%)`;
  if ($('lgWallBlurVal')) $('lgWallBlurVal').textContent = `${blur}px`;
  const dim = parseInt(localStorage.getItem(LG_WALL_DIM_KEY) || '18', 10) || 18;
  if ($('lgWallStatus') && document.body.classList.contains('has-wallpaper')) {
    $('lgWallStatus').textContent = lgWallLabel(_lgWallCurMode, blur, dim);
  }
}

function lgSetWallDim(v) {
  const dim = Math.max(0, Math.min(60, parseInt(v, 10) || 0));
  try { localStorage.setItem(LG_WALL_DIM_KEY, String(dim)); } catch (e) {}
  if ($('lgWallDimVal')) $('lgWallDimVal').textContent = `${dim}%`;
  lgUpdateWallScrim();
  const blur = parseInt(localStorage.getItem(LG_WALL_BLUR_KEY) || '4', 10) || 4;
  if ($('lgWallStatus') && document.body.classList.contains('has-wallpaper')) {
    $('lgWallStatus').textContent = lgWallLabel(_lgWallCurMode, blur, dim);
  }
}

(function initWallpaper() {
  try {
    if (window.ksu && typeof window.ksu.enableInsets === 'function') {
      window.ksu.enableInsets(true);
    }
  } catch (e) {}
  try {
    const mode = localStorage.getItem(LG_WALL_MODE_KEY);
    const saved = localStorage.getItem(LG_WALL_KEY);
    if (mode === 'none') {
      lgApplyWallpaper('', 'none');
    } else if (saved && mode !== 'system') {
      lgApplyWallpaper(saved, 'custom');
    } else {
      lgSyncSystemWallpaper(true);
    }
  } catch (e) {}
  const themeObs = new MutationObserver(lgUpdateWallScrim);
  themeObs.observe(document.documentElement, { attributes: true, attributeFilter: ['data-theme'] });
})();

function openWelcomeModal() {
  const m = $('welcomeModal');
  if (m) m.classList.add('open');
}

function closeWelcomeModal() {
  const m = $('welcomeModal');
  if (m) m.classList.remove('open');
  try { localStorage.setItem('myhorae_welcome_v1', '1'); } catch (e) {}
}

(function maybeShowWelcomeModal() {
  try {
    if (localStorage.getItem('myhorae_welcome_v1') !== '1') {
      openWelcomeModal();
    }
  } catch (e) {
    openWelcomeModal();
  }
})();
