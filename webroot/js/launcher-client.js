// IntelliSTAR Touchscreen UI Launcher Client
(function() {
  'use strict';

  let currentDuration = 0; // 0 = indefinite/until cleared
  let logAutoScroll = true;
  let logInterval = null;
  let audioContext = null;

  // Sound feedback for touch
  function playTouchSound() {
    try {
      if (!audioContext) audioContext = new (window.AudioContext || window.webkitAudioContext)();
      if (audioContext.state === 'suspended') audioContext.resume();
      const osc = audioContext.createOscillator();
      const gain = audioContext.createGain();
      osc.type = 'sine';
      osc.frequency.setValueAtTime(650, audioContext.currentTime);
      osc.frequency.exponentialRampToValueAtTime(400, audioContext.currentTime + 0.04);
      gain.gain.setValueAtTime(0.08, audioContext.currentTime);
      gain.gain.exponentialRampToValueAtTime(0.001, audioContext.currentTime + 0.04);
      osc.connect(gain);
      gain.connect(audioContext.destination);
      osc.start();
      osc.stop(audioContext.currentTime + 0.045);
    } catch (e) {}
  }

  function touchFeedback() {
    if (navigator.vibrate) {
      try { navigator.vibrate(18); } catch (e) {}
    }
    playTouchSound();
  }

  // Toast notifications
  function showToast(message, isError = false) {
    const toast = document.getElementById('toast');
    if (!toast) return;
    toast.textContent = message;
    toast.className = 'toast visible' + (isError ? ' error' : '');
    clearTimeout(toast._timer);
    toast._timer = setTimeout(() => {
      toast.className = 'toast';
    }, 3200);
  }

  // API Base URL helper
  function getApiBaseUrl() {
    if (window.location.protocol === 'file:' || (window.location.port && window.location.port !== '7080')) {
      const hostname = window.location.hostname || '127.0.0.1';
      return `http://${hostname}:7080`;
    }
    return '';
  }

  // API Call helper
  async function apiAction(action, payload = {}) {
    touchFeedback();
    try {
      const base = getApiBaseUrl();
      const res = await fetch(`${base}/api/launcher/action`, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ action, ...payload })
      });
      const data = await res.json();
      if (!res.ok || data.error) {
        throw new Error(data.error || 'Action failed');
      }
      if (data.message) showToast(data.message);
      refreshStatus();
      return data;
    } catch (err) {
      showToast(err.message, true);
      console.error('Action error:', err);
      throw err;
    }
  }

  // Status Polling
  async function refreshStatus() {
    try {
      const base = getApiBaseUrl();
      const res = await fetch(`${base}/api/launcher/status?t=${Date.now()}`);
      if (!res.ok) throw new Error('Status request failed');
      const data = await res.json();
      updateStatusUI(data);
    } catch (e) {
      // If relative fetch failed on non-7080 port or file protocol, try port 7080 explicitly
      try {
        const hostname = window.location.hostname || '127.0.0.1';
        const fallbackRes = await fetch(`http://${hostname}:7080/api/launcher/status?t=${Date.now()}`);
        if (fallbackRes.ok) {
          const data = await fallbackRes.json();
          updateStatusUI(data);
        }
      } catch {}
    }
  }

  function updateStatusUI(data) {
    const badge = document.getElementById('header-status-badge');
    const badgeText = document.getElementById('status-text');
    const forecastStateEl = document.getElementById('forecast-state-text');
    const networkPill = document.getElementById('network-pill');
    const activeAlertBanner = document.getElementById('active-alert-banner');
    const alertBannerText = document.getElementById('alert-banner-text');

    const engine = data.cpp || data.obs || {};
    const phase = engine.phase || (engine.processAlive ? 'running' : 'stopped');

    if (badge && badgeText) {
      badge.className = 'status-badge ' + (phase === 'running' ? 'running' : (phase === 'starting' ? 'starting' : (engine.error ? 'error' : 'stopped')));
      badgeText.textContent = 'C++: ' + phase.toUpperCase() + (engine.output ? ` (${engine.output.toUpperCase()})` : '');
    }

    const appBadge = document.getElementById('header-app-badge');
    const appBadgeText = document.getElementById('app-status-text');
    if (appBadge && appBadgeText) {
      const appHealth = data.app?.health || 'unavailable';
      if (appHealth === 'ready') {
        appBadge.className = 'status-badge running';
        appBadgeText.textContent = 'APP: ONLINE (PORT ' + (data.app?.port || 7070) + ')';
      } else if (appHealth === 'standby' || data.obs?.app?.standby) {
        appBadge.className = 'status-badge starting';
        appBadgeText.textContent = 'APP: STANDBY (ENCODER LIVE)';
      } else {
        appBadge.className = 'status-badge stopped';
        appBadgeText.textContent = 'APP: OFFLINE';
      }
    }

    if (forecastStateEl) {
      const fState = (data.forecast && data.forecast.state) ? data.forecast.state.toUpperCase() : 'IDLE';
      forecastStateEl.textContent = fState;
      forecastStateEl.style.color = fState === 'RUNNING' ? 'var(--emerald)' : (fState === 'STOP' || fState === 'STANDBY' ? 'var(--amber)' : 'var(--muted)');
    }

    // Mini status indicators in Master Broadcast Deck
    const engineMini = document.getElementById('engine-mini-status');
    const engineMiniDot = document.getElementById('engine-mini-dot');
    if (engineMini) {
      const appHealth = data.app?.health || 'unavailable';
      if (appHealth === 'ready') {
        engineMini.textContent = 'ONLINE';
        engineMini.style.color = 'var(--emerald)';
        if (engineMiniDot) { engineMiniDot.style.background = 'var(--emerald)'; engineMiniDot.style.boxShadow = '0 0 8px var(--emerald)'; }
      } else if (appHealth === 'standby' || data.obs?.app?.standby) {
        engineMini.textContent = 'STANDBY';
        engineMini.style.color = 'var(--amber)';
        if (engineMiniDot) { engineMiniDot.style.background = 'var(--amber)'; engineMiniDot.style.boxShadow = '0 0 8px var(--amber)'; }
      } else {
        engineMini.textContent = 'OFFLINE';
        engineMini.style.color = 'var(--rose)';
        if (engineMiniDot) { engineMiniDot.style.background = 'var(--rose)'; engineMiniDot.style.boxShadow = 'none'; }
      }
    }

    const playoutMiniDot = document.getElementById('playout-mini-dot');
    if (playoutMiniDot) {
      const fState = (data.forecast && data.forecast.state) ? data.forecast.state.toLowerCase() : 'idle';
      if (fState === 'running') {
        playoutMiniDot.style.background = 'var(--emerald)';
        playoutMiniDot.style.boxShadow = '0 0 8px var(--emerald)';
      } else if (fState === 'stop' || fState === 'standby') {
        playoutMiniDot.style.background = 'var(--amber)';
        playoutMiniDot.style.boxShadow = '0 0 8px var(--amber)';
      } else {
        playoutMiniDot.style.background = 'var(--muted)';
        playoutMiniDot.style.boxShadow = 'none';
      }
    }

    // Active streaming channel highlights
    const isLive = phase === 'running';
    const activeOutput = (engine.output || '').toLowerCase();
    document.getElementById('btn-start-hls')?.classList.toggle('channel-live-active', isLive && (activeOutput === 'hls' || activeOutput === 'dual'));
    document.getElementById('btn-start-youtube')?.classList.toggle('channel-live-active', isLive && (activeOutput === 'youtube' || activeOutput === 'dual'));
    document.getElementById('btn-start-dual')?.classList.toggle('channel-live-active', isLive && activeOutput === 'dual');
    document.getElementById('btn-start-ndi')?.classList.toggle('channel-live-active', isLive && activeOutput === 'ndi');

    // Update stop broadcast button state
    const stopObsBtn = document.getElementById('btn-stop-obs');
    if (stopObsBtn) {
      stopObsBtn.classList.toggle('is-broadcasting', isLive);
    }

    if (networkPill && data.ips && data.ips.length) {
      networkPill.innerHTML = `<span class="pill-dot"></span><span>Deck IP: <b>${data.ips[0]}:${window.location.port || 7080}</b></span>`;
    }

    // Active alert banner
    if (data.alert && data.alert.action === 'trigger' && data.alert.type) {
      if (activeAlertBanner) activeAlertBanner.style.display = 'flex';
      if (alertBannerText) alertBannerText.textContent = `Active Alert: ${data.alert.type}`;
    } else if (data.alert && (data.alert.action === 'quebec' || data.alert.action === 'all')) {
      if (activeAlertBanner) activeAlertBanner.style.display = 'flex';
      if (alertBannerText) alertBannerText.textContent = `Active Alert: ${data.alert.action === 'quebec' ? 'Québec En Alerte' : 'All Disaster Alerts'}`;
    } else {
      if (activeAlertBanner) activeAlertBanner.style.display = 'none';
    }

    // Active fetched alerts sync
    if (data.activeAlerts) {
      renderActiveAlertsUI(data.activeAlerts);
    }

    // Encoding preset UI sync
    if (data.encoding) {
      const backend = data.encoding.gpuBackend || 'opengl';
      const backendLabel = backend === 'vulkan' ? 'Vulkan' : 'OpenGL';
      const encPill = document.getElementById('current-encoding-pill');
      if (encPill) encPill.textContent = `${data.encoding.resolution} @ ${data.encoding.fps}fps · ${backendLabel}`;
      document.querySelectorAll('.encoding-res-btn').forEach(btn => {
        btn.classList.toggle('active', btn.getAttribute('data-res') === data.encoding.resolution);
      });
      document.querySelectorAll('.encoding-fps-btn').forEach(btn => {
        btn.classList.toggle('active', Number(btn.getAttribute('data-fps')) === Number(data.encoding.fps));
      });
      document.querySelectorAll('.encoding-backend-btn').forEach(btn => {
        btn.classList.toggle('active', btn.getAttribute('data-backend') === backend);
      });
    }

    // Interpolation UI sync
    if (data.interpolation !== undefined) {
      document.querySelectorAll('.interpolation-btn').forEach(btn => {
        const isEnabled = btn.getAttribute('data-enabled') === 'true';
        btn.classList.toggle('active', isEnabled === !!data.interpolation);
      });
    }

    // Update PC hardware stats
    updateSystemStatsUI(data.system, data);
  }

  // ---------------------------------------------------------------------------
  // Active Fetched Weather Alerts & Suppression Controls
  // ---------------------------------------------------------------------------
  let lastActiveAlertsData = { alerts: [], rules: [] };
  let selectedAlertForSuppression = null;

  function getAlertIcon(name) {
    const s = String(name || '').toLowerCase();
    if (s.includes('tornad')) return '🌪️';
    if (s.includes('orage') || s.includes('thunderstorm') || s.includes('severe')) return '⛈️';
    if (s.includes('flood') || s.includes('inondation')) return '🌊';
    if (s.includes('blizzard') || s.includes('hiver') || s.includes('winter') || s.includes('snow') || s.includes('neige') || s.includes('verglas')) return '❄️';
    if (s.includes('amber') || s.includes('urgence')) return '🚨';
    return '⚠️';
  }

  function formatRuleMode(mode, until) {
    switch (mode) {
      case 'instance': return 'Current Alert Only';
      case 'type-active': return 'Current Storm Event';
      case 'type-always': return 'Always Blocked';
      case 'type-timed': {
        if (!until) return 'Temporarily Muted';
        const mins = Math.max(1, Math.round((until - Date.now()) / 60000));
        if (mins < 60) return `Muted for ${mins}m`;
        const hours = (mins / 60).toFixed(1);
        return `Muted (${hours}h remaining)`;
      }
      default: return mode || 'Blocked';
    }
  }

  function escapeHtml(str) {
    if (!str) return '';
    return String(str)
      .replace(/&/g, '&amp;')
      .replace(/</g, '&lt;')
      .replace(/>/g, '&gt;')
      .replace(/"/g, '&quot;')
      .replace(/'/g, '&#39;');
  }

  function renderActiveAlertsUI(data) {
    if (!data) return;
    lastActiveAlertsData = data;
    const alerts = Array.isArray(data.alerts) ? data.alerts : [];
    const rules = Array.isArray(data.rules) ? data.rules : [];

    const countEl = document.getElementById('active-alerts-count');
    const dotEl = document.getElementById('active-alerts-indicator');
    const container = document.getElementById('active-alerts-container');
    const rulesBadge = document.getElementById('rules-count-badge');

    if (rulesBadge) rulesBadge.textContent = `(${rules.length})`;

    const liveAlerts = alerts.filter(a => !a.blockedBy);

    if (countEl) {
      countEl.textContent = `${alerts.length} Detected (${liveAlerts.length} broadcasting)`;
    }

    if (dotEl) {
      if (liveAlerts.length > 0) {
        dotEl.classList.add('has-active');
      } else {
        dotEl.classList.remove('has-active');
      }
    }

    if (!container) return;

    if (alerts.length === 0) {
      container.innerHTML = `
        <div class="empty-alerts-placeholder">
          <span>🟢 No active weather alerts detected for monitored locations.</span>
        </div>
      `;
      return;
    }

    container.innerHTML = '';
    alerts.forEach(alert => {
      const isBlocked = !!alert.blockedBy;
      const item = document.createElement('div');
      item.className = `active-alert-item ${isBlocked ? 'alert-suppressed' : 'alert-broadcasting'}`;

      const icon = getAlertIcon(alert.name);
      const badgeHtml = isBlocked
        ? `<span class="alert-badge-suppressed">SUPPRESSED (${formatRuleMode(alert.blockedBy.mode, alert.blockedBy.until)})</span>`
        : `<span class="alert-badge-live">BROADCASTING LIVE</span>`;

      const safeKey = encodeURIComponent(alert.key || '');
      const safeName = encodeURIComponent(alert.name || '');

      const actionBtnHtml = isBlocked
        ? `<button class="touch-btn btn-subtle btn-sm btn-action-unblock" data-rule-id="${alert.blockedBy.id || ''}" style="white-space: nowrap;">Unblock / Restore</button>`
        : `<button class="touch-btn btn-danger btn-sm btn-action-dismiss" data-key="${safeKey}" data-name="${safeName}" style="white-space: nowrap;">Remove / Filter ▾</button>`;

      item.innerHTML = `
        <div class="active-alert-meta">
          <div class="active-alert-title-row">
            <span style="font-size: 16px;">${icon}</span>
            <span class="alert-event-name">${escapeHtml(alert.name)}</span>
            ${badgeHtml}
          </div>
          ${alert.cityName ? `<div class="alert-city-text">📍 Sectors: ${escapeHtml(alert.cityName)}</div>` : ''}
          ${alert.description ? `<div class="alert-desc-snippet">${escapeHtml(alert.description)}</div>` : ''}
        </div>
        <div style="flex-shrink: 0;">
          ${actionBtnHtml}
        </div>
      `;

      container.appendChild(item);
    });

    // Wire up buttons
    container.querySelectorAll('.btn-action-dismiss').forEach(btn => {
      btn.addEventListener('click', (e) => {
        e.stopPropagation();
        touchFeedback();
        const key = decodeURIComponent(btn.getAttribute('data-key') || '');
        const target = alerts.find(a => a.key === key) || { key, name: decodeURIComponent(btn.getAttribute('data-name') || '') };
        openAlertRemoveModal(target);
      });
    });

    container.querySelectorAll('.btn-action-unblock').forEach(btn => {
      btn.addEventListener('click', (e) => {
        e.stopPropagation();
        touchFeedback();
        const ruleId = btn.getAttribute('data-rule-id');
        if (ruleId) unblockRule(ruleId);
      });
    });
  }

  function openAlertRemoveModal(alert) {
    selectedAlertForSuppression = alert;
    const modal = document.getElementById('alert-remove-modal');
    if (!modal) return;

    const nameEl = document.getElementById('modal-alert-name');
    const cityEl = document.getElementById('modal-alert-city');
    const descEl = document.getElementById('modal-alert-desc');
    const badgeEl = document.getElementById('modal-alert-badge');

    if (nameEl) nameEl.textContent = alert.name || 'Weather Alert';
    if (cityEl) cityEl.textContent = alert.cityName ? `📍 Sectors: ${alert.cityName}` : '';
    if (descEl) descEl.textContent = alert.description || alert.headline || 'No description provided';
    if (badgeEl) badgeEl.textContent = alert.severe ? 'SEVERE ALERT' : 'ACTIVE ALERT';

    modal.showModal();
  }

  async function applyAlertSuppression(choice) {
    if (!selectedAlertForSuppression) return;
    touchFeedback();

    let payload = {
      mode: 'instance',
      key: selectedAlertForSuppression.key,
      name: selectedAlertForSuppression.name
    };

    if (choice === 'type-active') {
      payload = { mode: 'type-active', name: selectedAlertForSuppression.name };
    } else if (choice === 'type-always') {
      payload = { mode: 'type-always', name: selectedAlertForSuppression.name };
    } else if (choice === 'type-timed-6') {
      payload = { mode: 'type-timed', name: selectedAlertForSuppression.name, hours: 6 };
    } else if (choice === 'type-timed-24') {
      payload = { mode: 'type-timed', name: selectedAlertForSuppression.name, hours: 24 };
    }

    try {
      const base = getApiBaseUrl();
      const res = await fetch(`${base}/api/alerts/suppress`, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload)
      });
      const data = await res.json();
      if (!res.ok || data.error) throw new Error(data.error || 'Failed to suppress alert');

      document.getElementById('alert-remove-modal')?.close();
      showToast(`Rule applied: ${formatRuleMode(payload.mode)} for "${selectedAlertForSuppression.name}"`);
      await fetchActiveAlerts();
    } catch (e) {
      showToast(e.message, true);
    }
  }

  async function unblockRule(ruleId) {
    try {
      const base = getApiBaseUrl();
      const res = await fetch(`${base}/api/alerts/suppress/${encodeURIComponent(ruleId)}`, {
        method: 'DELETE'
      });
      const data = await res.json();
      if (!res.ok || data.error) throw new Error(data.error || 'Failed to remove rule');

      showToast('Suppression rule removed. Alert restored.');
      await fetchActiveAlerts();
    } catch (e) {
      showToast(e.message, true);
    }
  }

  async function fetchActiveAlerts() {
    try {
      const base = getApiBaseUrl();
      const res = await fetch(`${base}/api/alerts/active?t=${Date.now()}`);
      if (!res.ok) return;
      const data = await res.json();
      renderActiveAlertsUI(data);
    } catch (e) {}
  }

  function openAlertRulesModal() {
    touchFeedback();
    const modal = document.getElementById('alert-rules-modal');
    const container = document.getElementById('rules-list-container');
    if (!modal || !container) return;

    const rules = lastActiveAlertsData.rules || [];
    if (rules.length === 0) {
      container.innerHTML = '<p style="color: var(--muted); text-align: center; padding: 24px;">No active alert suppression rules configured.</p>';
    } else {
      container.innerHTML = '';
      rules.forEach(rule => {
        const item = document.createElement('div');
        item.className = 'rule-item-card';

        const label = rule.label || rule.type || rule.key;
        const modeDesc = formatRuleMode(rule.mode, rule.until);

        item.innerHTML = `
          <div style="display: flex; flex-direction: column; gap: 4px;">
            <div style="display: flex; align-items: center; gap: 8px;">
              <span class="stat-badge" style="font-size: 10px;">${rule.mode.toUpperCase()}</span>
              <span style="font-weight: 700; color: #fff;">${escapeHtml(label)}</span>
            </div>
            <span style="font-size: 11px; color: var(--cyan);">${modeDesc}</span>
          </div>
          <button class="touch-btn btn-danger btn-sm btn-delete-rule" data-id="${rule.id}">Delete</button>
        `;
        container.appendChild(item);
      });

      container.querySelectorAll('.btn-delete-rule').forEach(btn => {
        btn.addEventListener('click', async (e) => {
          e.stopPropagation();
          touchFeedback();
          const id = btn.getAttribute('data-id');
          await unblockRule(id);
          openAlertRulesModal(); // re-render
        });
      });
    }

    modal.showModal();
  }

  function updateSystemStatsUI(sys) {
    if (!sys) return;

    // Hostname / Device
    const hostEl = document.getElementById('stat-hostname');
    if (hostEl && sys.hostname) {
      hostEl.textContent = `${sys.hostname} (${sys.platform || 'Linux'})`;
    }

    // CPU USAGE
    const cpuVal = document.getElementById('stat-cpu-usage');
    const cpuBar = document.getElementById('stat-cpu-usage-bar');
    if (cpuVal && sys.cpu) {
      const usage = typeof sys.cpu.usage === 'number' ? sys.cpu.usage : 0;
      cpuVal.textContent = `${usage.toFixed(1)}%`;
      if (cpuBar) {
        cpuBar.style.width = `${Math.min(100, Math.max(0, usage))}%`;
        cpuBar.className = 'stat-bar-fill' + (usage >= 90 ? ' hot' : (usage >= 75 ? ' warm' : ''));
      }
    }

    // CPU TEMP
    const tempVal = document.getElementById('stat-cpu-temp');
    const tempBar = document.getElementById('stat-cpu-temp-bar');
    if (tempVal && sys.cpu && sys.cpu.temp) {
      const c = sys.cpu.temp.celsius;
      const f = sys.cpu.temp.fahrenheit;
      tempVal.textContent = `${c}°C (${f}°F)`;
      if (tempBar) {
        const tempPct = Math.min(100, Math.max(0, ((c - 30) / 70) * 100));
        tempBar.style.width = `${tempPct}%`;
        tempBar.className = 'stat-bar-fill' + (c >= 85 ? ' hot' : (c >= 72 ? ' warm' : ' stat-temp-bar'));
      }
    } else if (tempVal) {
      tempVal.textContent = 'N/A';
      if (tempBar) tempBar.style.width = '0%';
    }

    // GPU USAGE
    const gpuVal = document.getElementById('stat-gpu-usage');
    const gpuBar = document.getElementById('stat-gpu-usage-bar');
    if (gpuVal && sys.gpu) {
      const gUsage = typeof sys.gpu.usage === 'number' ? sys.gpu.usage : 0;
      gpuVal.textContent = `${gUsage}%`;
      if (gpuBar) {
        gpuBar.style.width = `${Math.min(100, Math.max(0, gUsage))}%`;
        gpuBar.className = 'stat-bar-fill' + (gUsage >= 90 ? ' hot' : (gUsage >= 75 ? ' warm' : ''));
      }
    }

    // RAM
    const ramDetail = document.getElementById('stat-ram-detail');
    const ramPct = document.getElementById('stat-ram-pct');
    const ramBar = document.getElementById('stat-ram-bar');
    if (sys.ram) {
      if (ramDetail) ramDetail.textContent = `${sys.ram.usedGb} / ${sys.ram.totalGb} GB`;
      if (ramPct) ramPct.textContent = `${sys.ram.usagePercent}%`;
      if (ramBar) {
        const rPct = Math.min(100, Math.max(0, sys.ram.usagePercent || 0));
        ramBar.style.width = `${rPct}%`;
        ramBar.className = 'stat-bar-fill' + (rPct >= 90 ? ' hot' : (rPct >= 80 ? ' warm' : ''));
      }
    }

    // DISK
    const diskDetail = document.getElementById('stat-disk-detail');
    const diskPct = document.getElementById('stat-disk-pct');
    const diskBar = document.getElementById('stat-disk-bar');
    if (sys.disk) {
      if (diskDetail) diskDetail.textContent = `${sys.disk.usedGb} / ${sys.disk.totalGb} GB`;
      if (diskPct) diskPct.textContent = `${sys.disk.usagePercent}%`;
      if (diskBar) {
        const dPct = Math.min(100, Math.max(0, sys.disk.usagePercent || 0));
        diskBar.style.width = `${dPct}%`;
        diskBar.className = 'stat-bar-fill' + (dPct >= 90 ? ' hot' : (dPct >= 80 ? ' warm' : ''));
      }
    }
  }

  // Logs fetching
  async function fetchLogs() {
    const pre = document.getElementById('log-pre');
    const modalPre = document.getElementById('modal-log-pre');
    if (!pre) return;
    try {
      const base = getApiBaseUrl();
      const res = await fetch(`${base}/api/launcher/logs`);
      if (!res.ok) return;
      const text = await res.text();
      const content = text || 'No broadcast logs recorded yet.';
      pre.textContent = content;
      if (modalPre) modalPre.textContent = content;
      if (logAutoScroll) {
        pre.scrollTop = pre.scrollHeight;
        if (modalPre) modalPre.scrollTop = modalPre.scrollHeight;
      }
    } catch (e) {}
  }

  // Script Runner Modal
  async function openScriptsModal() {
    touchFeedback();
    const modal = document.getElementById('scripts-modal');
    const list = document.getElementById('scripts-list');
    if (!modal || !list) return;

    list.innerHTML = '<p style="color: var(--muted)">Loading available project scripts...</p>';
    modal.showModal();

    try {
      const base = getApiBaseUrl();
      const res = await fetch(`${base}/api/launcher/scripts`);
      const data = await res.json();
      list.innerHTML = '';
      if (data.scripts && data.scripts.length) {
        data.scripts.forEach(script => {
          const btn = document.createElement('button');
          btn.className = 'touch-btn btn-subtle';
          btn.style.width = '100%';
          btn.style.justifyContent = 'flex-start';
          btn.innerHTML = `<span class="btn-icon">⚡</span> <span>npm run <b>${script}</b></span>`;
          btn.onclick = async () => {
            modal.close();
            showToast(`Running npm run ${script}...`);
            await apiAction('run-script', { script });
          };
          list.appendChild(btn);
        });
      } else {
        list.innerHTML = '<p>No scripts found in package.json.</p>';
      }
    } catch (e) {
      list.innerHTML = `<p style="color: var(--rose)">Error loading scripts: ${e.message}</p>`;
    }
  }

  // Setup DOM Event Listeners
  function init() {
    // Quick Controls (Native C++ OpenGL Engine only)
    document.getElementById('btn-start-hls')?.addEventListener('click', () => apiAction('start-cpp', { output: 'hls' }));
    document.getElementById('btn-start-ndi')?.addEventListener('click', () => apiAction('start-cpp', { output: 'ndi' }));
    document.getElementById('btn-start-youtube')?.addEventListener('click', () => apiAction('start-cpp', { output: 'youtube' }));
    document.getElementById('btn-start-dual')?.addEventListener('click', () => apiAction('start-cpp', { output: 'dual' }));
    document.getElementById('btn-start-app')?.addEventListener('click', () => apiAction('start-app'));
    document.getElementById('btn-stop-app')?.addEventListener('click', () => apiAction('stop-app'));
    document.getElementById('btn-restart-app')?.addEventListener('click', () => apiAction('restart-app'));
    
    // Stop broadcast confirmation
    const stopModal = document.getElementById('stop-modal');
    document.getElementById('btn-stop-obs')?.addEventListener('click', () => {
      touchFeedback();
      if (stopModal) stopModal.showModal();
    });
    document.getElementById('btn-confirm-stop')?.addEventListener('click', () => {
      if (stopModal) stopModal.close();
      apiAction('stop-cpp');
    });
    document.getElementById('btn-cancel-stop')?.addEventListener('click', () => {
      touchFeedback();
      if (stopModal) stopModal.close();
    });

    // Sleep monitors confirmation
    const sleepMonitorsModal = document.getElementById('sleep-monitors-modal');
    const openSleepModal = () => {
      touchFeedback();
      if (sleepMonitorsModal) sleepMonitorsModal.showModal();
    };
    document.getElementById('btn-sleep-monitors')?.addEventListener('click', openSleepModal);
    document.getElementById('btn-header-sleep-monitors')?.addEventListener('click', openSleepModal);

    document.getElementById('btn-cancel-sleep-monitors')?.addEventListener('click', () => {
      touchFeedback();
      if (sleepMonitorsModal) sleepMonitorsModal.close();
    });

    document.getElementById('btn-confirm-sleep-monitors')?.addEventListener('click', async () => {
      if (sleepMonitorsModal) sleepMonitorsModal.close();
      showToast('Putting all monitors to sleep... (tap screen to wake)');
      await apiAction('sleep-monitors');
    });

    // Close instance confirmation
    const closeInstanceModal = document.getElementById('close-instance-modal');
    const openCloseModal = () => {
      touchFeedback();
      if (closeInstanceModal) closeInstanceModal.showModal();
    };
    document.getElementById('btn-close-instance')?.addEventListener('click', openCloseModal);
    document.getElementById('btn-header-close-instance')?.addEventListener('click', openCloseModal);

    document.getElementById('btn-cancel-close-instance')?.addEventListener('click', () => {
      touchFeedback();
      if (closeInstanceModal) closeInstanceModal.close();
    });

    document.getElementById('btn-confirm-close-instance')?.addEventListener('click', async () => {
      if (closeInstanceModal) closeInstanceModal.close();
      showToast('Closing IntelliSTAR instance completely...');
      try {
        await apiAction('close-instance');
      } catch (e) {}

      document.body.innerHTML = `
        <div style="display:flex;flex-direction:column;align-items:center;justify-content:center;height:100vh;background:#050b16;color:#fff;font-family:system-ui,sans-serif;text-align:center;padding:24px;">
          <div style="font-size:56px;margin-bottom:16px;">⏻</div>
          <h2 style="margin:0 0 8px 0;font-size:24px;">Instance Closed</h2>
          <p style="color:#94a3b8;font-size:15px;margin:0 0 20px 0;">The broadcast and launcher instance have been shut down.</p>
          <p style="color:#64748b;font-size:13px;">You may now close this window or tab.</p>
        </div>
      `;
      try { window.close(); } catch (e) {}
    });

    document.getElementById('btn-forecast-start')?.addEventListener('click', () => apiAction('forecast-start'));
    document.getElementById('btn-forecast-stop')?.addEventListener('click', () => apiAction('forecast-stop'));
    document.getElementById('btn-refresh')?.addEventListener('click', () => apiAction('refresh'));

    // Encoding Presets
    const getActiveBackend = () => {
      const btn = document.querySelector('.encoding-backend-btn.active');
      return btn ? btn.getAttribute('data-backend') : 'opengl';
    };

    document.querySelectorAll('.encoding-res-btn').forEach(btn => {
      btn.addEventListener('click', async () => {
        const resolution = btn.getAttribute('data-res');
        const activeFpsBtn = document.querySelector('.encoding-fps-btn.active');
        const fps = activeFpsBtn ? activeFpsBtn.getAttribute('data-fps') : '60';
        const gpuBackend = getActiveBackend();
        const res = await apiAction('set-encoding', { resolution, fps, gpuBackend });
        if (res && res.success) {
          showToast(`Preset: ${res.encoding.resolution.toUpperCase()} @ ${res.encoding.fps}fps (${res.encoding.gpuBackend === 'vulkan' ? 'Vulkan RADV' : 'OpenGL'})`);
          refreshStatus();
        }
      });
    });

    document.querySelectorAll('.encoding-fps-btn').forEach(btn => {
      btn.addEventListener('click', async () => {
        const fps = btn.getAttribute('data-fps');
        const activeResBtn = document.querySelector('.encoding-res-btn.active');
        const resolution = activeResBtn ? activeResBtn.getAttribute('data-res') : '1080p';
        const gpuBackend = getActiveBackend();
        const res = await apiAction('set-encoding', { resolution, fps, gpuBackend });
        if (res && res.success) {
          showToast(`Preset: ${res.encoding.resolution.toUpperCase()} @ ${res.encoding.fps}fps (${res.encoding.gpuBackend === 'vulkan' ? 'Vulkan RADV' : 'OpenGL'})`);
          refreshStatus();
        }
      });
    });

    document.querySelectorAll('.encoding-backend-btn').forEach(btn => {
      btn.addEventListener('click', async () => {
        const gpuBackend = btn.getAttribute('data-backend');
        const activeResBtn = document.querySelector('.encoding-res-btn.active');
        const activeFpsBtn = document.querySelector('.encoding-fps-btn.active');
        const resolution = activeResBtn ? activeResBtn.getAttribute('data-res') : '1080p';
        const fps = activeFpsBtn ? activeFpsBtn.getAttribute('data-fps') : '60';
        const res = await apiAction('set-encoding', { resolution, fps, gpuBackend });
        if (res && res.success) {
          showToast(`GPU Backend: ${gpuBackend === 'vulkan' ? 'Vulkan (RADV)' : 'OpenGL (RadeonSI)'} — restart broadcast to apply`);
          refreshStatus();
        }
      });
    });

    // Image Interpolation
    document.querySelectorAll('.interpolation-btn').forEach(btn => {
      btn.addEventListener('click', async () => {
        const enabled = btn.getAttribute('data-enabled') === 'true';
        const res = await apiAction('set-interpolation', { enabled });
        if (res && res.success) {
          showToast(`Interpolation: ${enabled ? 'Enabled' : 'Disabled'}`);
          refreshStatus();
        }
      });
    });

    // Duration pills
    document.querySelectorAll('.pill-btn[data-dur]').forEach(btn => {
      btn.addEventListener('click', () => {
        touchFeedback();
        document.querySelectorAll('.pill-btn[data-dur]').forEach(b => b.classList.remove('active'));
        btn.classList.add('active');
        currentDuration = parseInt(btn.getAttribute('data-dur'), 10) || 0;
      });
    });

    // Alert buttons
    document.querySelectorAll('.alert-card-btn[data-alert]').forEach(btn => {
      btn.addEventListener('click', () => {
        const type = btn.getAttribute('data-alert');
        if (type === 'clear') {
          apiAction('alert-clear');
        } else if (type === 'quebec') {
          apiAction('alert', { action: 'quebec', duration: currentDuration });
        } else if (type === 'all') {
          apiAction('alert', { action: 'all', duration: currentDuration });
        } else {
          apiAction('alert', { type, duration: currentDuration });
        }
      });
    });

    // LDL Message
    const msgInput = document.getElementById('message-input');
    document.getElementById('btn-send-message')?.addEventListener('click', () => {
      const text = (msgInput?.value || '').trim();
      if (text) {
        apiAction('message', { text });
      } else {
        showToast('Please enter a message', true);
      }
    });

    document.getElementById('btn-clear-message')?.addEventListener('click', () => {
      if (msgInput) msgInput.value = '';
      apiAction('message-clear');
    });

    // Preset Message chips
    document.querySelectorAll('.chip-btn[data-msg]').forEach(chip => {
      chip.addEventListener('click', () => {
        const text = chip.getAttribute('data-msg');
        if (msgInput) msgInput.value = text;
        apiAction('message', { text });
      });
    });

    // Tools
    document.getElementById('btn-tool-editor')?.addEventListener('click', () => {
      touchFeedback();
      window.open('http://' + window.location.hostname + ':7070/editor.html', '_blank');
      apiAction('open-editor');
    });
    document.getElementById('btn-tool-vlc')?.addEventListener('click', () => apiAction('open-vlc'));
    document.getElementById('btn-tool-check')?.addEventListener('click', () => apiAction('check-cpp', { output: 'hls' }));
    document.getElementById('btn-tool-setup')?.addEventListener('click', () => apiAction('build-cpp'));
    document.getElementById('btn-tool-scripts')?.addEventListener('click', openScriptsModal);
    document.getElementById('btn-close-scripts')?.addEventListener('click', () => {
      touchFeedback();
      document.getElementById('scripts-modal')?.close();
    });

    // Logs toolbar & modal
    document.getElementById('btn-refresh-logs')?.addEventListener('click', () => {
      touchFeedback();
      fetchLogs();
    });
    document.getElementById('btn-autoscroll-logs')?.addEventListener('click', () => {
      touchFeedback();
      logAutoScroll = !logAutoScroll;
      const btn = document.getElementById('btn-autoscroll-logs');
      if (btn) btn.textContent = logAutoScroll ? 'Scroll: ON' : 'Scroll: OFF';
    });
    document.getElementById('btn-expand-logs')?.addEventListener('click', () => {
      touchFeedback();
      const modal = document.getElementById('log-modal');
      if (modal) {
        modal.showModal();
        const modalPre = document.getElementById('modal-log-pre');
        if (modalPre) modalPre.scrollTop = modalPre.scrollHeight;
      }
    });
    document.getElementById('btn-close-log-modal')?.addEventListener('click', () => {
      touchFeedback();
      document.getElementById('log-modal')?.close();
    });

    // Active alerts & suppression
    document.getElementById('btn-manage-rules')?.addEventListener('click', openAlertRulesModal);
    document.getElementById('btn-close-rules-modal')?.addEventListener('click', () => {
      touchFeedback();
      document.getElementById('alert-rules-modal')?.close();
    });
    document.getElementById('btn-clear-all-rules')?.addEventListener('click', async () => {
      touchFeedback();
      try {
        const base = getApiBaseUrl();
        await fetch(`${base}/api/alerts/suppress/clear`, { method: 'POST' });
        showToast('All suppression rules cleared.');
        await fetchActiveAlerts();
        openAlertRulesModal();
      } catch (e) {
        showToast(e.message, true);
      }
    });

    document.getElementById('btn-refresh-alerts')?.addEventListener('click', () => {
      touchFeedback();
      fetchActiveAlerts();
      showToast('Alert feed refreshed.');
    });

    document.querySelectorAll('#alert-remove-modal .alert-option-btn[data-choice]').forEach(btn => {
      btn.addEventListener('click', () => {
        const choice = btn.getAttribute('data-choice');
        applyAlertSuppression(choice);
      });
    });

    document.getElementById('btn-cancel-alert-remove')?.addEventListener('click', () => {
      touchFeedback();
      document.getElementById('alert-remove-modal')?.close();
    });

    // Initial load & intervals
    refreshStatus();
    fetchActiveAlerts();
    fetchLogs();
    setInterval(refreshStatus, 2000);
    setInterval(fetchActiveAlerts, 4000);
    setInterval(fetchLogs, 4000);
  }

  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', init);
  } else {
    init();
  }
})();

