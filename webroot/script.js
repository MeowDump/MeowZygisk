import { exec, fullScreen } from './js/kernelsu.js';
const translations = window.MeowTranslations || {};
const RTL_LANGS = ['ar'];
const FEATURE_STATE_PATH = '/data/adb/treat_wheel/state';
const FEATURE_STATUS_PATH = '/data/adb/treat_wheel/status';
/* File-presence flags read by the native monitor / daemon. The marker being
   present means the feature is DISABLED, so an absent marker is the default
   (feature enabled). */
const IDLE_DETACH_MARKER = '/data/adb/rezygisk/disable_idle_detach';
const UNMOUNT_MODULES_MARKER = '/data/adb/rezygisk/disable_module_unmount';
const FEATURE_SETTING_KEYS = [
  'ignoring',
  'disable_prop_spoofing',
  'disable_gsi_hiding',
  'disable_zygote_mountinfo_leak_fixing',
  'disable_maps_hiding',
  'disable_revanced_mounts_umount',
  'disable_custom_font_loading',
  'disable_denylist_logic_inversion',
  'disable_module_loading_traces_hiding',
  'disable_frida_traces_hiding'
];
const FEATURE_DEFAULTS = {
  ignoring: false,
  disable_prop_spoofing: false,
  disable_gsi_hiding: false,
  disable_zygote_mountinfo_leak_fixing: false,
  disable_maps_hiding: false,
  disable_revanced_mounts_umount: true,
  disable_custom_font_loading: false,
  disable_denylist_logic_inversion: true,
  disable_module_loading_traces_hiding: false,
  disable_frida_traces_hiding: false
};
function storageGet(key, fallback) { try { return localStorage.getItem(key) || fallback; } catch (_) { return fallback; } }
function storageSet(key, value) { try { localStorage.setItem(key, value); } catch (_) {} }
let currentLang = storageGet('meowzygisk-lang', 'en');
let currentTheme = storageGet('meowzygisk-theme', 'light');
const THEME_MODES = ['light', 'dark'];
function applyTheme(mode = currentTheme) {
  currentTheme = THEME_MODES.includes(mode) ? mode : 'light';
  document.documentElement.dataset.theme = currentTheme;
  const dark = currentTheme === 'dark';
  const icon = document.getElementById('theme-icon');
  const button = document.getElementById('theme-toggle');
  const icons = { light: 'light_mode', dark: 'dark_mode' };
  if (icon) icon.textContent = icons[currentTheme];
  if (button) {
    button.title = t('changeTheme') + ': ' + t(currentTheme === 'light' ? 'themeLight' : 'themeDark');
    button.setAttribute('aria-label', button.title);
    button.dataset.themeMode = currentTheme;
  }
  document.querySelector('meta[name="theme-color"]')?.setAttribute('content', dark ? '#000000' : '#f7f7fb');
  document.documentElement.style.colorScheme = dark ? 'dark' : 'light';
  storageSet('meowzygisk-theme', currentTheme);
}
function cycleTheme() {
  const next = THEME_MODES[(THEME_MODES.indexOf(currentTheme) + 1) % THEME_MODES.length];
  storageSet('meowzygisk-theme', next);
  applyTheme(next);
  showToast(t('themeToast') + t(next === 'light' ? 'themeLight' : 'themeDark'));
}
function t(key) {
  return translations[currentLang]?.[key] ?? translations.en[key] ?? key;
}
const DIGIT_MAPS = { ar: ['٠','١','٢','٣','٤','٥','٦','٧','٨','٩'], zh: ['０','１','２','３','４','５','６','７','８','９'], ru: ['0','1','2','3','4','5','6','7','8','9'], en: ['0','1','2','3','4','5','6','7','8','9'] };
function localizeDigits(value) { const map = DIGIT_MAPS[currentLang] || DIGIT_MAPS.en; return String(value).replace(/[0-9]/g, digit => map[Number(digit)]); }
function roman(value) { const numerals = [[1000,'M'],[900,'CM'],[500,'D'],[400,'CD'],[100,'C'],[90,'XC'],[50,'L'],[40,'XL'],[10,'X'],[9,'IX'],[5,'V'],[4,'IV'],[1,'I']]; let n = Number(value); let result = ''; for (const [amount, symbol] of numerals) { while (n >= amount) { result += symbol; n -= amount; } } return result || '0'; }
function applyTranslations() {
  document.querySelectorAll('[data-i18n]').forEach(el => {
    const key = el.dataset.i18n;
    if (translations[currentLang]?.[key]) el.textContent = translations[currentLang][key];
  });
  document.querySelectorAll('[data-i18n-title]').forEach(el => { const key = el.dataset.i18nTitle; if (translations[currentLang]?.[key]) el.title = translations[currentLang][key]; });
  document.querySelectorAll('[data-i18n-placeholder]').forEach(el => { const key = el.dataset.i18nPlaceholder; if (translations[currentLang]?.[key]) el.placeholder = translations[currentLang][key]; });
  document.querySelectorAll('[data-i18n-aria]').forEach(el => { const key = el.dataset.i18nAria; if (translations[currentLang]?.[key]) el.setAttribute('aria-label', translations[currentLang][key]); });
  document.documentElement.lang = currentLang;
  document.documentElement.dir = RTL_LANGS.includes(currentLang) ? 'rtl' : 'ltr';
  updateLangPickerUI();
}
function updateLangPickerUI() {
  document.querySelectorAll('.lang-option').forEach(btn => btn.classList.toggle('active', btn.dataset.lang === currentLang));
}
function setLanguage(lang) {
  if (!translations[lang]) return;
  currentLang = lang;
  storageSet('meowzygisk-lang', lang);
  applyTranslations();
  render();
}
const state = {
  runtime: null,
  rawState: null,
  runtimeError: '',
  version: '—',
  device: {
    name: '—',
    android: '—',
    selinux: '—',
    abi: '—'
  },
  failedModules: new Set(),
  events: [],
  debugEnabled: false,
  debugBuild: false,
  idleDetachEnabled: true,
  unmountModulesEnabled: true,
  rezygiskFlagsBusy: false,
  featureSettings: { ...FEATURE_DEFAULTS },
  featureSettingsLoaded: false,
  featureSettingsBusy: false,
  featureSettingsError: '',
  morpheModules: [],
  morpheModulesLoaded: false,
  morpheModulesBusy: false,
  lastUpdated: 0
};
const $ = id => document.getElementById(id);
function showToast(message, duration = 2600) {
  const text = String(message || '').trim() || t('actionFailed');
  const el = $('toast');
  el.textContent = text;
  el.classList.add('show');
  clearTimeout(showToast.timer);
  showToast.timer = setTimeout(() => el.classList.remove('show'), duration);
}
async function run(command) {
  try { if (typeof exec !== 'function') throw new Error('KernelSU JavaScript bridge is unavailable'); return await exec(command); }
  catch (error) { return { errno: -1, stdout: '', stderr: String(error) }; }
}
async function readFile(path) {
  const r = await run('/system/bin/cat ' + shellQuote(path));
  return r.errno === 0 ? r.stdout.trim() : '';
}
function shellQuote(value) {
  return "'" + String(value).replace(/'/g, "'\\''") + "'";
}
function escapeHtml(value) {
  return String(value ?? '—').replace(/[&<>'"]/g, c => ({ '&':'&amp;','<':'&lt;','>':'&gt;',"'":'&#39;','"':'&quot;' }[c]));
}
function archName(key) {
  return key === '64' ? t('bit64') : t('bit32');
}
function isInjected(runtime, key) {
  return Number(runtime?.zygote?.[key]) === 1;
}
function architectureKeys(runtime) {
  const keys = [];
  if (runtime?.rezygiskd?.['64'] || runtime?.zygote?.['64'] !== undefined) keys.push('64');
  if (runtime?.rezygiskd?.['32'] || runtime?.zygote?.['32'] !== undefined) keys.push('32');
  return keys;
}
function modulesFor(runtime, key) {
  return Array.isArray(runtime?.rezygiskd?.[key]?.modules) ? runtime.rezygiskd[key].modules : [];
}
function isModuleFailed(key, name) {
  return state.failedModules.has(key + ' ' + name);
}
function moduleInventory(runtime) {
  const map = new Map();
  for (const key of ['64', '32']) {
    for (const name of modulesFor(runtime, key)) {
      if (!map.has(name)) map.set(name, { name, a64: false, a32: false, f64: false, f32: false });
      const entry = map.get(name);
      if (isModuleFailed(key, name)) entry[key === '64' ? 'f64' : 'f32'] = true;
      else entry[key === '64' ? 'a64' : 'a32'] = true;
    }
  }
  for (const entry of map.values()) entry.failed = !entry.a64 && !entry.a32;
  return [...map.values()].sort((a, b) => a.name.localeCompare(b.name));
}
function classifyAbis(value) {
  const abis = String(value || '').split(',').map(v => v.trim()).filter(Boolean);
  const has64 = abis.some(v => ['arm64-v8a', 'x86_64', 'riscv64'].includes(v));
  const has32 = abis.some(v => ['armeabi-v7a', 'armeabi', 'x86', 'riscv32'].includes(v));
  if (has64 && has32) return t('arch64And32');
  if (has64) return t('arch64Only');
  if (has32) return t('arch32Only');
  return abis.join(' + ') || '—';
}
async function loadDeviceInfo() {
  const [manufacturer, model, android, fingerprint, selinux] = await Promise.all([
    run('/system/bin/getprop ro.product.manufacturer').then(r => r.stdout?.trim() || ''),
    run('/system/bin/getprop ro.product.model').then(r => r.stdout?.trim() || ''),
    run('/system/bin/getprop ro.build.version.release').then(r => r.stdout?.trim() || ''),
    run('/system/bin/getprop ro.build.fingerprint').then(r => r.stdout?.trim() || ''),
    run('/system/bin/getenforce').then(r => r.stdout?.trim() || ''),
  ]);
  state.device.name = [manufacturer, model].filter(Boolean).join(' ') || '—';
  state.device.android = android ? 'Android ' + android : '—';
  state.device.fingerprint = fingerprint || '';
  state.device.fingerprintShort = shortFingerprint(fingerprint);
  state.device.selinux = selinux || '—';
}
// Brand/device/name:release/build/incremental:type/tags -> Brand/device:release/build/incremental
function shortFingerprint(fp) {
  if (!fp) return '—';
  const colon = fp.indexOf(':');
  if (colon < 0) return fp;
  const head = fp.slice(0, colon).split('/');
  const tail = fp.slice(colon + 1).split(':')[0];
  if (head.length < 2 || !tail) return fp;
  return head[0] + '/' + head[1] + ':' + tail;
}
async function loadFeatureSettings() {
  const path = shellQuote(FEATURE_STATE_PATH);
  const script = [
    'set -e',
    '/system/bin/mkdir -p /data/adb/treat_wheel',
    `[ -f ${path} ] || : > ${path}`,
    `if ! /system/bin/grep -q '^disable_revanced_mounts_umount=' ${path}; then printf '%s\\n' 'disable_revanced_mounts_umount=true' >> ${path}; fi`,
    `if ! /system/bin/grep -q '^disable_denylist_logic_inversion=' ${path}; then printf '%s\\n' 'disable_denylist_logic_inversion=true' >> ${path}; fi`,
    `/system/bin/cat ${path}`
  ].join('; ');
  const result = await run('/system/bin/sh -c ' + shellQuote(script));
  if (result.errno !== 0) {
    state.featureSettingsError = (result.stderr || '').trim() || `errno ${result.errno}`;
    state.featureSettingsLoaded = false;
    showToast(t('actionFailed') + ': ' + state.featureSettingsError, 4500);
    return false;
  }
  const values = { ...FEATURE_DEFAULTS };
  String(result.stdout || '').split(/\r?\n/).forEach(line => {
    const separator = line.indexOf('=');
    if (separator < 1) return;
    const key = line.slice(0, separator).trim();
    if (Object.prototype.hasOwnProperty.call(values, key)) {
      values[key] = line.slice(separator + 1).trim() === 'true';
    }
  });
  state.featureSettings = values;
  state.featureSettingsError = '';
  state.featureSettingsLoaded = true;
  return true;
}
async function saveFeatureSettings() {
  const contents = FEATURE_SETTING_KEYS
    .map(key => `${key}=${state.featureSettings[key] ? 'true' : 'false'}`)
    .join('\n') + '\n';
  const tempPath = FEATURE_STATE_PATH + '.meowzygisk.tmp';
  const script = [
    'set -e',
    '/system/bin/mkdir -p /data/adb/treat_wheel',
    `printf %s ${shellQuote(contents)} > ${shellQuote(tempPath)}`,
    `/system/bin/chmod 0644 ${shellQuote(tempPath)}`,
    `/system/bin/mv -f ${shellQuote(tempPath)} ${shellQuote(FEATURE_STATE_PATH)}`,
    `/system/bin/rm -f ${shellQuote(FEATURE_STATUS_PATH)}`
  ].join('; ');
  const result = await run('/system/bin/sh -c ' + shellQuote(script));
  if (result.errno !== 0) {
    state.featureSettingsError = (result.stderr || '').trim() || `errno ${result.errno}`;
    showToast(t('actionFailed') + ': ' + state.featureSettingsError, 4500);
    return false;
  }
  state.featureSettingsError = '';
  return true;
}
function renderFeatureSettings() {
  document.querySelectorAll('[data-feature-setting]').forEach(row => {
    const key = row.dataset.featureSetting;
       const enabled = key === 'ignoring' || key === 'disable_denylist_logic_inversion'
      ? Boolean(state.featureSettings[key])
      : !Boolean(state.featureSettings[key]);
    const ignoring = Boolean(state.featureSettings.ignoring);
    const isMagisk = String(state.runtime?.root || '').toLowerCase().includes('magisk');
    const restrictedDenylist = key === 'disable_denylist_logic_inversion' && !isMagisk;
    const disabled = !state.featureSettingsLoaded || state.featureSettingsBusy || (ignoring && key !== 'ignoring') || restrictedDenylist;
    row.disabled = disabled;
    row.setAttribute('aria-pressed', enabled ? 'true' : 'false');
    row.querySelector('.toggle')?.classList.toggle('on', enabled);
    if (key === 'disable_denylist_logic_inversion') {
      row.classList.toggle('is-enabled', enabled);
      row.classList.toggle('is-disabled', !enabled);
      const status = $('magisk-detection-status');
      const stateLabel = $('magisk-detection-state');
      if (status) status.textContent = isMagisk ? (enabled ? t('enabled') : t('disabled')) : t('magiskOnly');
      if (stateLabel) stateLabel.textContent = isMagisk ? (enabled ? 'ON' : 'OFF') : t('na');
    }
  });
}
async function toggleFeatureSetting(key) {
  if (!FEATURE_SETTING_KEYS.includes(key) || state.featureSettingsBusy) return;
  const row = document.querySelector(`[data-feature-setting="${key}"]`);
  if (row?.disabled) return;
  const previous = { ...state.featureSettings };
  state.featureSettings[key] = !state.featureSettings[key];
  state.featureSettingsBusy = true;
  renderFeatureSettings();
  const saved = await saveFeatureSettings();
  state.featureSettingsBusy = false;
  if (!saved) state.featureSettings = previous;
  renderFeatureSettings();
  if (saved) showToast(t('settingsSaved'));
}
async function loadMorpheModules() {
  state.morpheModulesBusy = true;
  renderMorpheModules();
  const script = String.raw`
    for dir in /data/adb/modules/*; do
      [ -d "$dir" ] || continue
      prop="$dir/module.prop"
      [ -f "$prop" ] || continue
      id=$(sed -n 's/^id=//p' "$prop" | head -n 1)
      name=$(sed -n 's/^name=//p' "$prop" | head -n 1)
      description=$(sed -n 's/^description=//p' "$prop" | head -n 1)
      [ -n "$id" ] || id=$(/system/bin/basename "$dir")
      [ -n "$name" ] || name=$id
      config="$dir/tw_config"
      module_type=''
      allow='false'
      if [ -f "$config" ]; then
        module_type=$(sed -n 's/^module_type=//p' "$config" | head -n 1)
        allow=$(sed -n 's/^allow_umount=//p' "$config" | head -n 1)
      fi
      case "$id $name $description $module_type" in
        *[Mm][Oo][Rr][Pp][Hh][Ee]*)
          [ "$allow" = 'true' ] && enabled=1 || enabled=0
          printf '%s\t%s\t%s\n' "$id" "$name" "$enabled"
          ;;
      esac
    done
  `;
  const result = await run('/system/bin/sh -c ' + shellQuote(script));
  state.morpheModulesBusy = false;
  if (result.errno !== 0) {
    state.morpheModulesLoaded = false;
    state.morpheModules = [];
    renderMorpheModules();
    showToast(t('readModulesFailed') + ': ' + (result.stderr || `errno ${result.errno}`), 4000);
    return false;
  }
  state.morpheModules = String(result.stdout || '').split(/\r?\n/).filter(Boolean).map(line => {
    const [id, name, enabled] = line.split('\t');
    return { id, name: name || id, enabled: enabled === '1' };
  }).filter(module => module.id && /^[A-Za-z0-9._-]+$/.test(module.id));
  state.morpheModulesLoaded = true;
  renderMorpheModules();
  return true;
}
function renderMorpheModules() {
  const container = $('morphe-module-list');
  if (!container) return;
  const refresh = $('morphe-refresh-btn');
  if (refresh) refresh.disabled = state.morpheModulesBusy;
  if (state.morpheModulesBusy) {
    container.innerHTML = '<div class="empty">' + escapeHtml(t('loadingMorphe')) + '</div>';
    return;
  }
  if (!state.morpheModulesLoaded) {
    container.innerHTML = '<div class="empty">' + escapeHtml(t('loadModulesFailed')) + '</div>';
    return;
  }
  if (!state.morpheModules.length) {
    container.innerHTML = '<div class="empty">' + escapeHtml(t('noMorpheModules')) + '</div>';
    return;
  }
  container.innerHTML = state.morpheModules.map(module =>
    '<button class="action-row morphe-module-row" type="button" data-morphe-module="' + escapeHtml(module.id) + '" aria-pressed="' + (module.enabled ? 'true' : 'false') + '" ' + (state.morpheModulesBusy ? 'disabled' : '') + '>' +
      '<span class="action-icon"><span class="material-symbols-rounded">extension</span></span>' +
      '<span class="action-copy"><strong>' + escapeHtml(module.name) + '</strong><small>' + escapeHtml(module.id) + '</small></span>' +
      '<span class="toggle ' + (module.enabled ? 'on' : '') + '"><span></span></span>' +
    '</button>'
  ).join('');
  container.querySelectorAll('[data-morphe-module]').forEach(row => {
    row.addEventListener('click', () => toggleMorpheModule(row.dataset.morpheModule));
  });
}
async function toggleMorpheModule(id) {
  if (state.morpheModulesBusy || !/^[A-Za-z0-9._-]+$/.test(String(id))) return;
  const module = state.morpheModules.find(item => item.id === id);
  if (!module) return;
  const nextEnabled = !module.enabled;
  state.morpheModulesBusy = true;
  renderMorpheModules();
  const moduleDir = '/data/adb/modules/' + id;
  const configPath = moduleDir + '/tw_config';
  const tempPath = configPath + '.meowzygisk.tmp';
  const script = [
    'set -e',
    '[ -d ' + shellQuote(moduleDir) + ' ]',
    '[ ! -f ' + shellQuote(moduleDir + '/disable') + ' ]',
    'if [ -f ' + shellQuote(configPath) + ' ]; then /system/bin/grep -vE "^(module_type|allow_umount)=" ' + shellQuote(configPath) + ' > ' + shellQuote(tempPath) + ' || true; else : > ' + shellQuote(tempPath) + '; fi',
    'printf "%s\\n" ' + shellQuote('module_type=morphe') + ' ' + shellQuote('allow_umount=' + (nextEnabled ? 'true' : 'false')) + ' >> ' + shellQuote(tempPath),
    '/system/bin/chmod 0644 ' + shellQuote(tempPath),
    '/system/bin/mv -f ' + shellQuote(tempPath) + ' ' + shellQuote(configPath)
  ].join('; ');
  const result = await run('/system/bin/sh -c ' + shellQuote(script));
  state.morpheModulesBusy = false;
  if (result.errno !== 0) {
    showToast(t('updateMorpheFailed') + ': ' + (result.stderr || `errno ${result.errno}`), 4000);
    renderMorpheModules();
    return;
  }
  module.enabled = nextEnabled;
  renderMorpheModules();
  showToast((nextEnabled ? t('morpheEnabled') : t('morpheDisabled')));
}
async function loadDebugState() {
  const debugging = await run('[ -e /data/adb/rezygisk/debugging ]');
  state.debugEnabled = debugging.errno === 0;
  state.debugBuild = debugging.errno === 0;
}
async function loadRezygiskFlags() {
  const [idle, unmount] = await Promise.all([
    run('[ -e ' + shellQuote(IDLE_DETACH_MARKER) + ' ]'),
    run('[ -e ' + shellQuote(UNMOUNT_MODULES_MARKER) + ' ]')
  ]);
  /* Marker present (errno 0) means the feature is disabled. */
  state.idleDetachEnabled = idle.errno !== 0;
  state.unmountModulesEnabled = unmount.errno !== 0;
}
async function setRezygiskFlag(markerPath, enableFeature) {
  /* Enabling the feature removes the disable marker; disabling creates it. */
  const command = enableFeature
    ? '/system/bin/rm -f ' + shellQuote(markerPath)
    : '/system/bin/sh -c ' + shellQuote('/system/bin/mkdir -p /data/adb/rezygisk && : > ' + shellQuote(markerPath));
  const result = await run(command);
  return result.errno === 0 ? '' : ((result.stderr || '').trim() || `errno ${result.errno}`);
}
async function toggleRezygiskFlag(markerPath, stateKey) {
  if (state.rezygiskFlagsBusy) return;
  state.rezygiskFlagsBusy = true;
  renderRezygiskFlags();
  const enableFeature = !state[stateKey];
  const error = await setRezygiskFlag(markerPath, enableFeature);
  if (!error) state[stateKey] = enableFeature;
  state.rezygiskFlagsBusy = false;
  renderRezygiskFlags();
  if (error) {
    showToast(t('actionFailed') + ': ' + error, 4500);
    return;
  }
  showToast(t('settingsSaved'));
}
function renderRezygiskFlags() {
  const rows = [
    { btn: 'idle-detach-toggle-btn', toggle: 'idle-detach-toggle', on: state.idleDetachEnabled },
    { btn: 'unmount-modules-toggle-btn', toggle: 'unmount-modules-toggle', on: state.unmountModulesEnabled }
  ];
  for (const row of rows) {
    const button = $(row.btn);
    if (button) {
      button.disabled = state.rezygiskFlagsBusy;
      button.setAttribute('aria-pressed', row.on ? 'true' : 'false');
    }
    $(row.toggle)?.classList.toggle('on', row.on);
  }
}
async function loadVersion() {
  const prop = await readFile('/data/adb/modules/rezygisk/module.prop');
  const match = prop.match(/^version=(.*)$/m);
  state.version = match ? match[1].trim() : '—';
}
async function loadDiagnostics() {
  /* One shell call for both files. load_failed: "<bits> <module>" per module the Zygote could not
     load. events: "<code> <detail>" per notable event recorded by the module scripts and monitor. */
  const r = await run('for f in load_failed events; do echo "##$f"; /system/bin/cat /data/adb/rezygisk/$f 2>/dev/null; done');
  const sections = { load_failed: [], events: [] };
  let current = null;
  for (const line of (r.stdout || '').split('\n')) {
    const trimmed = line.trim();
    if (trimmed.startsWith('##')) { current = sections[trimmed.slice(2)] || null; continue; }
    if (current && trimmed) current.push(trimmed);
  }
  state.failedModules = new Set(sections.load_failed);
  state.events = sections.events.map(line => {
    const space = line.indexOf(' ');
    return space < 0 ? { code: line, detail: '' } : { code: line.slice(0, space), detail: line.slice(space + 1) };
  });
}
async function loadRuntime() {
  await loadDiagnostics();
  const raw = await readFile('/data/adb/rezygisk/state.json');
  state.rawState = raw || '';
  state.runtimeError = '';
  if (!raw) {
    state.runtime = null;
    return;
  }
  try {
    state.runtime = JSON.parse(raw);
  } catch (error) {
    state.runtime = null;
    state.runtimeError = t('jsonReadError');
  }
}
function overall(runtime) {
  if (state.runtimeError) return { kind: 'bad', label: t('unavailable'), title: t('runtimeUnavailable'), desc: t('jsonReadError') };
  if (!runtime) return { kind: 'bad', label: t('unavailable'), title: t('runtimeUnavailable'), desc: t('noStateFile') };
  const keys = architectureKeys(runtime);
  const injected = keys.filter(k => isInjected(runtime, k));
  const running = keys.filter(k => Number(runtime?.rezygiskd?.[k]?.state) === 1);
  if (!keys.length) return { kind: 'warn', label: t('waiting'), title: t('noArchReported'), desc: t('monitorNotPublished') };
  if (injected.length === keys.length && running.length === keys.length) return { kind: 'ok', label: t('operational'), title: t('everythingWorking'), desc: t('zygoteRunning') };
  if (injected.length) return { kind: 'warn', label: t('partial'), title: t('partiallyInitialized'), desc: t('partialDesc') };
  return { kind: 'bad', label: t('notReady'), title: t('zygoteNotActive'), desc: t('noZygotePath') };
}
function setHero(status) {
  const card = $('hero-card');
  const icon = $('hero-icon');
  card.dataset.state = status.kind;
  card.style.borderColor = status.kind === 'ok' ? 'rgba(66,217,155,.18)' : status.kind === 'warn' ? 'rgba(245,184,75,.18)' : 'rgba(255,109,125,.18)';
  icon.textContent = status.kind === 'ok' ? 'verified' : status.kind === 'warn' ? 'warning' : 'error';
  icon.style.color = status.kind === 'ok' ? 'var(--c-success)' : status.kind === 'warn' ? 'var(--c-warning)' : 'var(--c-error)';
  icon.style.background = status.kind === 'ok' ? 'rgba(66,217,155,.1)' : status.kind === 'warn' ? 'rgba(245,184,75,.1)' : 'rgba(255,109,125,.1)';
  $('hero-label').textContent = status.label;
  $('hero-label').style.color = status.kind === 'ok' ? 'var(--c-success)' : status.kind === 'warn' ? 'var(--c-warning)' : 'var(--c-error)';
  $('hero-title').textContent = status.title;
  $('hero-description').textContent = status.desc;
}
function renderMetrics(runtime) {
  const keys = architectureKeys(runtime);
  const injected = keys.filter(k => isInjected(runtime, k)).length;
  const monitorActive = Boolean(runtime) && Number(runtime?.monitor?.state) === 0;
  $('metric-monitor').textContent = runtime ? (monitorActive ? t('active') : t('stopped')) : '—';
  const monitorPanel = document.querySelector('.monitor-panel');
  if (monitorPanel) monitorPanel.dataset.state = runtime ? (monitorActive ? 'active' : 'inactive') : 'unknown';
  $('metric-monitor').classList.toggle('is-inactive', Boolean(runtime) && !monitorActive);
  $('metric-root').textContent = runtime?.root || '—';
}
function renderArchitectures(runtime) {
  const keys = architectureKeys(runtime);
  if (!keys.length) {
    $('arch-grid').innerHTML = '<div class="runtime-empty">' + t('noArchPublished') + '</div>';
    return;
  }
  $('arch-grid').innerHTML = keys.map(key => {
    const daemon = Number(runtime?.rezygiskd?.[key]?.state) === 1;
    const injected = isInjected(runtime, key);
    const mods = modulesFor(runtime, key).filter(name => !isModuleFailed(key, name));
    const stateClass = injected && daemon ? 'ok' : daemon || injected ? 'warning' : 'error';
    const stateText = injected && daemon ? t('ready') : daemon ? t('daemonOnly') : injected ? t('injected') : t('notReadyShort');
    return '<div class="runtime-arch-row"><strong class="runtime-arch-name">' + archName(key) + '</strong><span class="runtime-arch-separator">|</span><span class="runtime-arch-count">' + localizeDigits(mods.length) + ' ' + t('modules') + '</span><span class="runtime-arch-separator">|</span><span class="runtime-status ' + stateClass + '">' + stateText + '</span></div>';
  }).join('');
}
function renderModules(runtime) {
  const modules = moduleInventory(runtime);
  const query = ($('module-search')?.value || '').trim().toLowerCase();
  const visible = modules.filter(module => module.name.toLowerCase().includes(query));
  $('module-table').innerHTML = visible.length ? visible.map(module => {
    const arches = [module.a64 ? '64-bit' : '', module.a32 ? '32-bit' : ''].filter(Boolean).join(' · ') || [module.f64 ? '64-bit' : '', module.f32 ? '32-bit' : ''].filter(Boolean).join(' · ') || '—';
    const partial = !module.failed && (module.f64 || module.f32);
    const statusClass = module.failed ? ' failed' : partial ? ' partial' : '';
    const statusText = module.failed ? t('loadFailed') : partial ? t('loadPartial') : t('injected');
    return '<div class="module-list-row"><span class="module-list-icon material-symbols-rounded">extension</span><div class="module-list-copy"><strong title="' + escapeHtml(module.name) + '">' + escapeHtml(module.name) + '</strong></div><span class="module-list-arches">' + arches + '</span><span class="module-list-status' + statusClass + '"><i></i>' + statusText + '</span></div>';
  }).join('') : '<div class="module-empty">' + (modules.length ? t('noSearchMatches') : t('noModulesReported')) + '</div>';
}
const WARNING_EVENTS = { daemon_restart: 'noticeDaemonRestart', wheel_crashed: 'noticeWheelCrashed', wheel_missing: 'noticeWheelMissing' };
function renderNotices() {
  const card = $('notices-card');
  if (!card) return;
  const items = [];
  const failed = moduleInventory(state.runtime).filter(m => m.failed || m.f64 || m.f32).length;
  if (failed) items.push(t('noticeModuleFailed').replace('{n}', localizeDigits(failed)));
  const seen = new Set();
  for (const event of state.events) {
    const key = WARNING_EVENTS[event.code];
    if (!key) continue;
    const text = t(key).replace('{detail}', event.detail);
    if (seen.has(text)) continue;
    seen.add(text);
    items.push(text);
  }
  card.hidden = !items.length;
  $('notices-list').innerHTML = items.map(text => '<li>' + escapeHtml(text) + '</li>').join('');
}
function renderRecovery() {
  const card = $('recovery-card');
  const problem = Boolean(state.runtimeError || !state.runtime);
  card.hidden = !problem;
  if (problem) $('recovery-message').textContent = state.runtimeError ? t('jsonReadError') : t('noStateFile');
}
function render() {
  const status = overall(state.runtime);
  setHero(status);
  renderMetrics(state.runtime);
  renderArchitectures(state.runtime);
  renderModules(state.runtime);
  renderRecovery();
  renderNotices();
  $('brand-version').textContent = state.version === '—' ? t('standaloneZygisk') : 'v' + state.version;
  $('sidebar-status').textContent = status.label;
  $('device-fingerprint').textContent = state.device.fingerprintShort || '—';
  $('selinux-status').textContent = state.device.selinux;
  renderRezygiskFlags();
  renderFeatureSettings();
}
let staticInfoLoaded = false;
let refreshInProgress = false;
async function refresh(includeStatic = false) {
  if (refreshInProgress) return;
  refreshInProgress = true;
  try {
    if (!staticInfoLoaded || includeStatic) {
      await Promise.all([loadRuntime(), loadVersion(), loadDeviceInfo(), loadDebugState(), loadRezygiskFlags(), loadFeatureSettings()]);
      staticInfoLoaded = true;
    } else {
      await Promise.all([loadRuntime(), loadRezygiskFlags(), state.featureSettingsLoaded ? null : loadFeatureSettings()]);
    }
    render();
  } catch (error) {
    state.runtimeError = String(error?.message || error || t('actionFailed'));
    try { render(); } catch (_) {}
    showToast(t('uiRefreshFailed') + ': ' + state.runtimeError, 5000);
  } finally {
    refreshInProgress = false;
  }
}
async function copyText(text) {
  try { await navigator.clipboard.writeText(text); showToast(t('copied')); return; } catch (_) {}
  try { const area = document.createElement('textarea'); area.value = text; document.body.appendChild(area); area.select(); document.execCommand('copy'); area.remove(); showToast(t('copied')); } catch (_) { showToast(t('clipboardUnavailable')); }
}
function diagnosticReport() {
  const modules = moduleInventory(state.runtime);
  const keys = architectureKeys(state.runtime);
  const monitorState = state.runtime ? (Number(state.runtime?.monitor?.state) === 0 ? 'Active' : 'Stopped') : 'Unavailable';
  const architectureState = keys.length ? keys.map(k => archNameEnglish(k) + ': ' + (isInjected(state.runtime, k) ? 'Injected' : 'Not injected')).join(', ') : 'Unavailable';
  const daemonState = keys.length ? keys.map(k => archNameEnglish(k) + ': ' + (Number(state.runtime?.rezygiskd?.[k]?.state) === 1 ? 'Running' : 'Stopped')).join(', ') : 'Unavailable';
  const status = overall(state.runtime);
  return [
    'Meow Zygisk Information',
    '========================',
    '',
    'Version:         ' + state.version,
    'Device:          ' + state.device.name,
    'Android:         ' + state.device.android,
    'Fingerprint:     ' + (state.device.fingerprint || '—'),
    'SELinux:         ' + state.device.selinux,
    '',
    'Overall status:  ' + status.title,
    'Monitor:         ' + monitorState,
    'Architectures:   ' + architectureState,
    'MeowZygisk daemon:',
    daemonState,
    'Root implementation: ' + (state.runtime?.root || 'Unknown'),
    'Loaded modules:     ' + (modules.filter(m => !m.failed).map(m => m.name).join(', ') || 'None'),
    'Failed modules:     ' + (modules.filter(m => m.failed || m.f64 || m.f32).map(m => m.name + (m.failed ? '' : ' (' + [m.f64 ? '64-bit' : '', m.f32 ? '32-bit' : ''].filter(Boolean).join(', ') + ')')).join(', ') || 'None'),
    'Events:            ' + (state.events.map(e => e.code + (e.detail ? ' (' + e.detail + ')' : '')).join('; ') || 'None'),
    '',
    'Debug build: ' + (state.debugBuild ? 'Yes' : 'No'),
    'Debug logging: ' + (state.debugEnabled ? t('enabled') : t('disabled')),
    state.runtimeError ? 'Runtime error: ' + state.runtimeError : ''
  ].filter(Boolean).join('\n');
}
function archNameEnglish(key) {
  return key === '64' ? '64-bit' : '32-bit';
}
function reportBug() {
  const overlay = $('report-overlay');
  overlay.classList.add('show');
  overlay.setAttribute('aria-hidden', 'false');
}
function closeReportBug() {
  const overlay = $('report-overlay');
  overlay.classList.remove('show');
  overlay.setAttribute('aria-hidden', 'true');
}
function openFeatureGuide() {
  const overlay = $('info-overlay');
  overlay.classList.add('show');
  overlay.setAttribute('aria-hidden', 'false');
}
function closeFeatureGuide() {
  const overlay = $('info-overlay');
  overlay.classList.remove('show');
  overlay.setAttribute('aria-hidden', 'true');
}
$('theme-toggle').addEventListener('click', cycleTheme);
$('copy-report-btn').addEventListener('click', () => copyText(diagnosticReport()));
$('copy-information-btn').addEventListener('click', () => copyText(diagnosticReport()));
$('idle-detach-toggle-btn').addEventListener('click', () => toggleRezygiskFlag(IDLE_DETACH_MARKER, 'idleDetachEnabled'));
const unmountWarning = $('unmount-warning');
const closeUnmountWarning = () => { unmountWarning.hidden = true; };
$('unmount-modules-toggle-btn').addEventListener('click', () => {
  if (state.rezygiskFlagsBusy) return;
  /* Turning the feature OFF stops unmounting and can expose root/modules, so
     confirm first. Turning it back ON is applied immediately. */
  if (state.unmountModulesEnabled) {
    unmountWarning.hidden = false;
  } else {
    toggleRezygiskFlag(UNMOUNT_MODULES_MARKER, 'unmountModulesEnabled');
  }
});
$('unmount-cancel').addEventListener('click', closeUnmountWarning);
$('unmount-confirm').addEventListener('click', async () => {
  closeUnmountWarning();
  await toggleRezygiskFlag(UNMOUNT_MODULES_MARKER, 'unmountModulesEnabled');
});
$('report-bug-btn').addEventListener('click', reportBug);
$('recovery-report').addEventListener('click', reportBug);
$('report-close').addEventListener('click', closeReportBug);
$('report-overlay').querySelector('.report-backdrop').addEventListener('click', closeReportBug);
$('info-btn').addEventListener('click', openFeatureGuide);
$('info-close').addEventListener('click', closeFeatureGuide);
$('info-backdrop').addEventListener('click', closeFeatureGuide);
const pauseWarning = $('pause-warning');
const closePauseWarning = () => {
  pauseWarning.hidden = true;
};
document.querySelectorAll('[data-feature-setting]').forEach(row => {
  row.addEventListener('click', () => {
    if (row.dataset.featureSetting === 'ignoring') {
      if (state.featureSettings.ignoring) {
        toggleFeatureSetting('ignoring');
      } else {
        pauseWarning.hidden = false;
      }
      return;
    }
    toggleFeatureSetting(row.dataset.featureSetting);
  });
});
$('pause-cancel').addEventListener('click', closePauseWarning);
$('pause-confirm').addEventListener('click', async () => {
  closePauseWarning();
  await toggleFeatureSetting('ignoring');
});
$('module-search').addEventListener('input', () => renderModules(state.runtime));
$('morphe-refresh-btn').addEventListener('click', loadMorpheModules);
const langPicker = $('lang-picker');
$('lang-btn').addEventListener('click', () => { langPicker.classList.add('show'); langPicker.setAttribute('aria-hidden', 'false'); });
function openExternalUrl(url) {
  const command = '/system/bin/am start -a android.intent.action.VIEW -d ' + shellQuote(url);
  run(command).then(result => {
    if (result.errno !== 0) showToast(t('unableOpenLink'));
  });
}
$('support-btn').addEventListener('click', () => openExternalUrl('https://meowdump.github.io'));
const githubUrl = 'https://github.com/MeowDump/MeowZygisk';
document.querySelectorAll('.brand-github').forEach(link => {
  link.addEventListener('click', event => {
    event.preventDefault();
    openExternalUrl(githubUrl);
  });
});
langPicker.querySelector('.lang-picker-backdrop').addEventListener('click', () => { langPicker.classList.remove('show'); langPicker.setAttribute('aria-hidden', 'true'); });
langPicker.querySelector('.lang-picker-close').addEventListener('click', () => { langPicker.classList.remove('show'); langPicker.setAttribute('aria-hidden', 'true'); });
document.querySelectorAll('.lang-option').forEach(btn => btn.addEventListener('click', () => { setLanguage(btn.dataset.lang); langPicker.classList.remove('show'); langPicker.setAttribute('aria-hidden', 'true'); }));
document.addEventListener('keydown', e => {
  if (e.key === 'Escape') { closeReportBug(); closeFeatureGuide(); }
  if (e.key.toLowerCase() === 'r' && !['INPUT', 'TEXTAREA'].includes(document.activeElement.tagName)) refresh();
});
const TAB_ORDER = ['home', 'hiding', 'modules'];
let currentTabIndex = 0;
function setActiveTab(tab) {
  const idx = TAB_ORDER.indexOf(tab);
  if (idx < 0 || idx === currentTabIndex) {
    if (idx < 0) return;
  }
  const dir = idx > currentTabIndex ? 1 : idx < currentTabIndex ? -1 : 0;
  currentTabIndex = idx;
  document.querySelectorAll('.tab-panel').forEach(p => {
    const on = p.dataset.tab === tab;
    p.classList.remove('from-left', 'from-right');
    p.classList.toggle('active', on);
    if (on && dir !== 0) {
      void p.offsetWidth; // restart the animation
      p.classList.add(dir > 0 ? 'from-right' : 'from-left');
    }
  });
  document.querySelectorAll('.tab-link, .tab-bar-item').forEach(b => {
    const on = b.dataset.tab === tab;
    b.classList.toggle('active', on);
    if (b.getAttribute('role') === 'tab') b.setAttribute('aria-selected', on ? 'true' : 'false');
  });
  try { window.scrollTo({ top: 0, behavior: 'auto' }); } catch (_) { window.scrollTo(0, 0); }
}
document.querySelectorAll('.tab-link, .tab-bar-item').forEach(b => {
  b.addEventListener('click', e => { e.preventDefault(); setActiveTab(b.dataset.tab); });
});

// Swipe left/right to move between tabs.
(function enableTabSwipe() {
  const zone = document.querySelector('.main') || document.body;
  let x0 = null, y0 = null, t0 = 0, tracking = false;
  const noSwipe = sel => el => el && el.closest && el.closest(sel);
  zone.addEventListener('touchstart', e => {
    if (e.touches.length !== 1) { tracking = false; return; }
    const tgt = e.target;
    // Ignore gestures starting on controls that scroll/consume horizontal drag.
    if (['INPUT', 'TEXTAREA', 'SELECT'].includes(tgt.tagName) || noSwipe('.toggle, .module-search, input')(tgt)) { tracking = false; return; }
    const t = e.touches[0];
    x0 = t.clientX; y0 = t.clientY; t0 = Date.now(); tracking = true;
  }, { passive: true });
  zone.addEventListener('touchend', e => {
    if (!tracking || x0 === null) return;
    tracking = false;
    const t = e.changedTouches[0];
    const dx = t.clientX - x0, dy = t.clientY - y0, dt = Date.now() - t0;
    x0 = y0 = null;
    if (dt > 700) return;
    if (Math.abs(dx) < 60 || Math.abs(dx) < Math.abs(dy) * 1.6) return;
    const next = currentTabIndex + (dx < 0 ? 1 : -1);
    if (next >= 0 && next < TAB_ORDER.length) setActiveTab(TAB_ORDER[next]);
  }, { passive: true });
})();

applyTheme(currentTheme);
applyTranslations();
try { if (typeof fullScreen === 'function') fullScreen(true); } catch (_) {}
refresh(true);
loadMorpheModules();
setInterval(() => refresh(false), 15000);
