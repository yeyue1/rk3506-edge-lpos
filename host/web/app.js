const state = { history: [], peltHistory: [], env: null };

const STATE_ZH = {
  ACTIVE: "活跃运行",
  ECO: "节能待机",
  IDLE_PENDING: "休眠预检",
  DEEP_DOZE: "深度休眠",
  MAINTENANCE: "维护窗口",
  THERMAL_THROTTLE: "高温限频",
  OFFLINE: "守护进程离线",
  UNKNOWN: "未知",
};

const PROFILE_ZH = {
  PERFORMANCE: "性能模式",
  BALANCED: "均衡甜点",
  ECO: "节能模式",
  AUTO_DOZE: "自动休眠",
  UNKNOWN: "未知",
};

const TAG_ZH = {
  BOOT: "系统启动",
  M0_ONLINE: "M0 上线",
  M0_BATCH: "样本回传",
  M0_PULSE: "硬件脉冲",
  M0_SIMALERT: "M0 告警注入",
  PROFILE: "档位切换",
  GOV_CHG: "调频器切换",
  STATE_CHG: "状态迁移",
  WL_ACQ: "持锁申请",
  WL_REL: "持锁释放",
  WL_EXPIRE: "持锁超时",
  WL_RECLAIM: "泄漏熔断",
  THERMAL_TRIP: "高温限频",
  THERMAL_RECOVER: "温控恢复",
  JOB_BATCH: "批量调度",
  JOB_ADD: "新增任务",
  DOZE_SKIP: "深睡拦截",
  DOZE_BREAKER: "频醒熔断",
  CALIBRATE: "功耗校准",
  DEVPM_CTRL: "外设功耗",
  DEVPM_WAKE: "唤醒源切换",
  BENCH_BEGIN: "压测接管",
  BENCH_END: "压测恢复",
};

function $(id) { return document.getElementById(id); }

// HTML escape for any dynamic (board-provided) string interpolated into innerHTML.
function esc(v) {
  return String(v == null ? "" : v)
    .replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;")
    .replace(/"/g, "&quot;").replace(/'/g, "&#39;");
}

function num(v, fallback) {
  const n = Number(v);
  return Number.isFinite(n) ? n : fallback;
}

function toast(msg, isErr = false, target = "cmd") {
  const txt = `[${new Date().toLocaleTimeString("zh-CN")}] ${msg}`;
  const color = isErr ? "#fda4af" : "#22d3ee";
  const el = $(target === "lab" ? "lab-toast" : "cmd-toast");
  if (el) {
    el.textContent = txt;
    el.style.color = color;
  }
}

function formatM0Flags(f) {
  const parts = [];
  if (f & 0x01) parts.push("已布防");
  if (f & 0x02) parts.push("高温告警");
  if (f & 0x04) parts.push("传感过期");
  if (f & 0x08) parts.push("环覆写");
  if (f & 0x10) parts.push("模拟注入");
  if (f & 0x20) parts.push("已发脉冲");
  if (f & 0x40) parts.push("温升突变");
  if (f & 0x80) parts.push("75%高水位");
  return parts.length ? parts.join("|") : "正常 (0x0)";
}

async function apiPost(url, payload, label, target = "cmd") {
  toast(`正在执行：${label} ...`, false, target);
  try {
    const r = await fetch(url, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(payload),
    });
    const d = await r.json();
    if (d.ok) {
      toast(`${label} 成功 -> ${JSON.stringify(d)}`, false, target);
    } else {
      const hint = d.hint ? ` (${d.hint})` : "";
      toast(`${label} 失败${hint} -> ${JSON.stringify(d)}`, true, target);
    }
  } catch (e) {
    toast(`${label} 请求异常: ${e}`, true, target);
  }
}

function setProfile(profile) {
  apiPost("/api/profile", { profile }, `切换功耗档位为【${PROFILE_ZH[profile] || profile}】`, "cmd");
}
function setGovernor(governor) {
  apiPost("/api/gov", { governor }, `切换内核 CPUFreq 调频器为【${governor}】`, "lab");
}
function runBench(mode) {
  const names = {
    burn: "3核 NEON+DDR 真实热烤机 (12秒)",
    pelt: "PELT 32ms 方波对比 (schedutil vs ondemand)",
    cfs: "CFS nice 权重公平性与 P50/P99 唤醒尾延迟压测",
    uclamp: "Linux UtilClamp (uclamp_min/max) 夹紧实测",
    race: "Race-to-Idle 5档能效与能量延迟积 (EDP) 对比",
  };
  apiPost("/api/bench", { action: "start", mode }, `启动真实压测：${names[mode] || mode}`, "lab");
}
function stopBench() {
  apiPost("/api/bench", { action: "stop" }, "停止正在运行的压测任务", "lab");
}
function startPerfetto(mode, duration_s) {
  const mLabel = mode === "power" ? "轻量功耗/跨深睡" : "全量调度+功耗";
  apiPost("/api/perfetto/capture", { mode, duration_s },
    `启动 Perfetto 原生追踪录制【${mLabel} ${duration_s}s】`, "lab");
}
function startPerfettoCustom() {
  const mode = $("pf-mode") ? $("pf-mode").value : "full";
  const dur = parseInt(($("pf-dur") && $("pf-dur").value) || "10", 10);
  startPerfetto(mode, dur);
}
function injectFault(type) {
  const names = {
    leak: "注入唤醒锁泄漏（8秒后自动熔断）",
    thermal: "注入 78°C 高温限频故障",
    m0alert: "注入 M0 高温告警与 GPIO0_B7 唤醒脉冲",
    clear: "清除全部注入故障",
  };
  apiPost("/api/fault", { type }, names[type] || type);
}
function m0Cmd(cmd) {
  const names = {
    ping: "M0 CRC16 心跳探测",
    pulse: "M0 触发 GPIO0_B7 硬件唤醒脉冲",
    batch: "M0 排空 32 槽 SRAM 样本环入 WAL 库",
    rst: "重置 M0 告警与错误计数器",
  };
  apiPost("/api/m0", { cmd }, names[cmd] || cmd);
}
function triggerSleep() {
  const arm_sec = parseInt($("sleep-arm").value || "15", 10);
  apiPost("/api/sleep", { arm_sec }, `触发 OP-TEE ARMOFF_DDRPD 深度休眠（M0 布防 ${arm_sec}s）`);
}
function wlAction(action) {
  const name = $("wl-name").value.trim() || "demo_task";
  const timeout_ms = parseInt($("wl-tmo").value || "0", 10);
  const label = action === "acquire"
    ? `申请唤醒锁「${name}」（超时 ${timeout_ms} ms）`
    : `释放唤醒锁「${name}」`;
  apiPost("/api/wakelock", { action, name, timeout_ms }, label);
}
function bsReset() {
  apiPost("/api/batterystats", { action: "reset" }, "重置 BatteryStats 进程能耗归因统计");
}
function jobPreset() {
  apiPost("/api/job", { action: "preset" }, "添加 30s/60s/90s 经典可延迟合并任务");
}
function jobRunDue() {
  apiPost("/api/job", { action: "run" }, "立即触发 JobScheduler 批量合并维护窗口");
}
function jobReset() {
  apiPost("/api/job", { action: "reset" }, "重置 JobScheduler 调度统计");
}
function jobDel(name) {
  apiPost("/api/job", { action: "del", name }, `删除后台调度任务「${name}」`);
}
function bbCapture() {
  apiPost("/api/blackbox", { action: "capture", reason: "WEB_MANUAL" }, "冻结 BlackBox 30 秒飞行记录现场");
}
async function bbShow(id) {
  const box = $("bb-viewer");
  if (!box) return;
  box.textContent = `正在读取 BlackBox 故障包 #${id} ...`;
  try {
    const r = await fetch(`/api/blackbox/show?id=${id}`);
    const d = await r.json();
    box.textContent = JSON.stringify(d, null, 2);
  } catch (e) {
    box.textContent = `读取故障包失败: ${e}`;
  }
}
function devpmSet(device, value) {
  apiPost("/api/devpm", { action: "set", device, value }, `设置外设「${device}」电源策略为 ${value}`);
}
function toggleWakeup(device) {
  const dpm = (state.env && state.env.devpm) || {};
  const wm = dpm.wakeup_matrix || {};
  const cur = device === "usb2_phy" ? wm.usb_phy : wm.uart0;
  const next = cur === "enabled" ? "disabled" : "enabled";
  apiPost("/api/devpm", { action: "wakeup", device, value: next },
    `切换 ${device === "usb2_phy" ? "USB0/USB1 PHY" : "UART0 串口"} 深睡硬件唤醒为 ${next}`);
}
function toggleEthAutodown() {
  const dpm = (state.env && state.env.devpm) || {};
  const next = !dpm.eth_eco_autodown;
  apiPost("/api/devpm", { action: "eth_autodown", enabled: next },
    `${next ? "开启" : "关闭"} ECO 档位无网线自动下电 eth0`);
}

function drawChart(canvasId, series, opts) {
  const cv = $(canvasId);
  if (!cv) return;
  const dpr = window.devicePixelRatio || 1;
  const w = cv.clientWidth || 500;
  const h = cv.height;
  if (cv.width !== Math.floor(w * dpr)) {
    cv.width = Math.floor(w * dpr);
    cv.height = Math.floor(h * dpr);
  }
  const ctx = cv.getContext("2d");
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, w, h);

  const pad = { l: 44, r: 12, t: 12, b: 22 };
  const pw = w - pad.l - pad.r;
  const ph = h - pad.t - pad.b;

  ctx.strokeStyle = "#1d2a40";
  ctx.lineWidth = 1;
  ctx.font = "10.5px Consolas, monospace";
  ctx.fillStyle = "#7c8ea8";
  const steps = 4;
  for (let i = 0; i <= steps; i++) {
    const y = pad.t + (ph * i) / steps;
    ctx.beginPath(); ctx.moveTo(pad.l, y); ctx.lineTo(w - pad.r, y); ctx.stroke();
    const val = opts.maxY - ((opts.maxY - opts.minY) * i) / steps;
    ctx.fillText(val.toFixed(opts.dec || 0), 4, y + 3);
  }

  if (opts.thresholdY !== undefined) {
    const ty = pad.t + ph * (1 - (opts.thresholdY - opts.minY) / (opts.maxY - opts.minY));
    ctx.save();
    ctx.setLineDash([5, 4]);
    ctx.strokeStyle = "#64748b";
    ctx.beginPath(); ctx.moveTo(pad.l, ty); ctx.lineTo(w - pad.r, ty); ctx.stroke();
    ctx.restore();
  }

  const pts = (opts.points || state.history).slice(-120);
  if (pts.length < 2) return;

  for (const s of series) {
    ctx.strokeStyle = s.color;
    ctx.lineWidth = 2;
    ctx.beginPath();
    pts.forEach((p, idx) => {
      const x = pad.l + (pw * idx) / (pts.length - 1);
      const v = Math.max(opts.minY, Math.min(opts.maxY, s.get(p)));
      const y = pad.t + ph * (1 - (v - opts.minY) / (opts.maxY - opts.minY));
      if (idx === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
    });
    ctx.stroke();
  }
}

function render(env) {
  state.env = env;
  const online = !!env.board_online;
  const planned = !!env.planned_sleep;
  const dot = $("conn-dot");
  dot.className = "brand-dot " + (online ? "online" : "offline");
  const cb = $("conn-badge");
  cb.textContent = online ? "开发板在线" : (planned ? "OP-TEE 深度休眠中" : "连接中断 / 重启中");
  cb.className = "pill " + (online ? "online" : "offline");
  const sbBan = $("sleep-banner");
  sbBan.classList.toggle("hidden", online);
  if (!online) {
    sbBan.textContent = planned
      ? "计划内 OP-TEE ARMOFF_DDRPD 深度休眠中 — Cortex-M0 32KB SRAM Tickless 哨兵持续按 32kHz 计时与采样，等待 GPIO0_B7 硬件脉冲自动唤醒..."
      : `开发板 ADB 连接中断（非计划休眠）：${env.last_error || "可能正在重启、USB 断开或守护进程未启动"}`;
  }

  const snap = env.snapshot;
  if (!snap || !snap.a7) return;
  const a7 = snap.a7;
  const pw = snap.power || {};
  const m0 = pw.m0 || {};
  const tsdb = snap.tsdb || {};

  const stName = pw.state || "UNKNOWN";
  const sb = $("state-badge");
  sb.textContent = `当前状态: ${STATE_ZH[stName] || stName}`;
  const stCls = stName === "THERMAL_THROTTLE" ? "state-thermal"
    : stName === "ECO" ? "state-eco"
    : stName === "IDLE_PENDING" ? "state-pending"
    : stName === "MAINTENANCE" ? "state-maint"
    : "state-active";
  sb.className = "pill " + stCls;
  const prName = pw.profile || "UNKNOWN";
  $("profile-badge").textContent = `当前档位: ${PROFILE_ZH[prName] || prName}`;

  // 异构双核拓扑 & 策略仲裁状态
  const customGov = pw.custom_gov || "";
  const benchActive = !!pw.bench_active || !!(env.bench && env.bench.running);
  const benchMode = pw.bench_mode || (env.bench && env.bench.mode) || "";
  const thermalLock = !!pw.thermal_throttled || stName === "THERMAL_THROTTLE";

  $("topo-gov").textContent = `调频: ${a7.governor} (上限 ${(a7.cpu_max_khz / 1000).toFixed(0)}M)`;
  if ($("lab-gov-now")) {
    const tag = thermalLock ? " · 高温锁定"
      : benchActive ? ` · 压测接管(${benchMode.toUpperCase()})`
      : customGov ? " · 自定义覆盖"
      : "";
    $("lab-gov-now").textContent =
      `${a7.governor} (${(a7.cpu_freq_khz / 1000).toFixed(0)}/${(a7.cpu_max_khz / 1000).toFixed(0)} MHz · ${(a7.vdd_arm_uv / 1000).toFixed(1)} mV${tag})`;
  }
  if ($("power-arb-badge")) {
    const ab = $("power-arb-badge");
    if (thermalLock) {
      ab.textContent = "高温保护最高优先锁定";
      ab.className = "pill state-thermal";
    } else if (benchActive) {
      ab.textContent = `压测接管中 (${benchMode.toUpperCase()}) · 已暂停自动休眠`;
      ab.className = "pill state-pending";
    } else if (customGov) {
      ab.textContent = `自定义调频覆盖: ${customGov}`;
      ab.className = "pill state-active";
    } else {
      ab.textContent = `档位主控生效 (${PROFILE_ZH[prName] || prName})`;
      ab.className = "pill online";
    }
  }
  const govBtns = {
    schedutil: "btn-gov-schedutil",
    ondemand: "btn-gov-ondemand",
    conservative: "btn-gov-conservative",
  };
  for (const [g, bid] of Object.entries(govBtns)) {
    const b = $(bid);
    if (b) {
      b.classList.toggle("btn-primary", a7.governor === g);
      b.disabled = benchActive || thermalLock;
    }
  }
  const profBtns = {
    PERFORMANCE: "btn-prof-perf",
    BALANCED: "btn-prof-bal",
    ECO: "btn-prof-eco",
    AUTO_DOZE: "btn-prof-auto",
  };
  for (const [pr, bid] of Object.entries(profBtns)) {
    const b = $(bid);
    if (b) {
      b.classList.toggle("btn-primary", prName === pr);
      b.disabled = benchActive;
    }
  }
  if ($("btn-sleep")) {
    $("btn-sleep").disabled = benchActive;
  }
  $("topo-freq").textContent = `${(a7.cpu_freq_khz / 1000).toFixed(0)} MHz`;
  $("topo-uv").textContent = `${(a7.vdd_arm_uv / 1000).toFixed(1)} mV`;
  $("topo-cores").textContent = `${a7.cpu_online_cnt} / 3`;
  $("topo-a7-temp").textContent = `${(a7.temp_mc / 1000).toFixed(1)} °C`;
  $("topo-pw").textContent = `${a7.power_mw_est} mW`;

  $("topo-rtt").textContent = `延迟: ${m0.rtt_us || 0} µs | 误码: ${m0.crc_errors || 0}`;
  $("topo-m0-status").textContent = m0.online ? "在线 (32KB SRAM Tickless)" : "离线";
  $("topo-m0-ticks").textContent = `${m0.ticks_s || 0} 秒`;
  $("topo-m0-temp").textContent = `${((m0.temp_mc || 0) / 1000).toFixed(1)} °C`;
  $("topo-m0-ring").textContent = `${m0.ring_count || 0} / 48`;
  $("topo-m0-wakes").textContent = `${m0.wake_pulses || 0} 次`;
  $("topo-m0-alerts").textContent = `${m0.timer_irqs || 0} / ${m0.alert_count || 0}`;

  // 核心指标卡
  $("kpi-pw").innerHTML = `${a7.power_mw_est} <small>mW</small>`;
  $("kpi-util").textContent = `CPU 负载: ${(a7.cpu_util_x10 / 10).toFixed(1)}% | 中断: ${a7.irq_rate}/秒 | 活跃时钟: ${a7.clk_enabled}`;
  $("kpi-susp").innerHTML = `${a7.suspend_success} <small>次成功</small>`;
  $("kpi-susp-sub").textContent = `失败: ${a7.suspend_fail} 次 | 框架编排周期: ${pw.sleep_cycles || 0} 次`;
  $("kpi-wl").innerHTML = `${pw.active_wakelocks || 0} <small>个持锁</small>`;
  $("kpi-wl-sub").textContent = `泄漏强制回收: ${pw.wakelock_reclaims || 0} 次 | 高温限频: ${pw.thermal_trips || 0} 次`;
  $("kpi-tsdb").innerHTML = `${tsdb.total_records || 0} <small>条记录</small>`;
  $("kpi-tsdb-sub").textContent = `${tsdb.active_dir || "--"} (${tsdb.segment_count || 0} 段, 修复 ${tsdb.repairs_count || 0} 次)`;

  // 内存与 8 路 SARADC
  $("mem-info").textContent = `可用内存: ${(a7.mem_avail_kb / 1024).toFixed(1)} / ${(a7.mem_total_kb / 1024).toFixed(1)} MB`;
  const mvs = a7.saradc_mv || [];
  const raws = a7.saradc_raw || [];
  $("saradc-grid").innerHTML = mvs.map((mv, idx) => {
    const pct = Math.min(100, Math.round((mv / 1800) * 100));
    return `<div class="adc-cell">
      <div class="adc-hdr"><span>通道 ${idx}</span><span>原码:${raws[idx] ?? 0}</span></div>
      <div class="adc-val">${mv} mV</div>
      <div class="adc-bar"><div class="adc-fill" style="width:${pct}%"></div></div>
    </div>`;
  }).join("");

  // 实时点入历史环
  const pt = {
    t: snap.boot_ms,
    freq: a7.cpu_freq_khz,
    uv: a7.vdd_arm_uv,
    temp: a7.temp_mc,
    m0_temp: m0.temp_mc || 0,
    pw: a7.power_mw_est,
  };
  if (!state.history.length || state.history[state.history.length - 1].t !== pt.t) {
    state.history.push(pt);
    if (state.history.length > 300) state.history.shift();
  }

  drawChart("chart-dvfs", [
    { color: "#22d3ee", get: p => p.freq / 1000 },
    { color: "#f59e0b", get: p => p.uv / 1000 },
    { color: "#10b981", get: p => p.pw },
  ], { minY: 0, maxY: 1700, dec: 0 });

  drawChart("chart-temp", [
    { color: "#f43f5e", get: p => p.temp / 1000 },
    { color: "#22d3ee", get: p => p.m0_temp / 1000 },
  ], { minY: 15, maxY: 85, dec: 0, thresholdY: 65 });

  // 内核 PELT & Energy Model 渲染
  const sched = snap.sched || {};
  if ($("sched-caps")) {
    $("sched-caps").textContent =
      `PELT:${sched.sched_debug_ok ? "ON" : "OFF"} | EM:${sched.energy_model_ok ? "ON" : "OFF"} | UCLAMP:${sched.uclamp_ok ? "ON" : "OFF"}`;
  }
  const cpus = sched.cpus || [];
  if ($("pelt-grid") && cpus.length) {
    const colors = ["var(--cyan)", "var(--emerald)", "var(--amber)"];
    $("pelt-grid").innerHTML = cpus.map((c, idx) => {
      const pct = Math.min(100, Math.round((c.util_avg / 1024) * 100));
      return `<div class="pelt-cell">
        <div class="pelt-hdr"><span>CPU${c.id} (运行队:${c.nr_running})</span><span>等待:${c.avg_wait_us}µs</span></div>
        <div class="pelt-val" style="color:${colors[idx % 3]}">util ${c.util_avg} <small>/1024</small></div>
        <div class="adc-bar"><div class="adc-fill" style="width:${pct}%;background:${colors[idx % 3]}"></div></div>
        <div class="pelt-sub">est:${c.util_est} run:${c.runnable_avg} ld:${c.load_avg}</div>
      </div>`;
    }).join("");

    const pp = { t: snap.boot_ms, u0: cpus[0]?.util_avg || 0, u1: cpus[1]?.util_avg || 0, u2: cpus[2]?.util_avg || 0 };
    if (!state.peltHistory.length || state.peltHistory[state.peltHistory.length - 1].t !== pp.t) {
      state.peltHistory.push(pp);
      if (state.peltHistory.length > 120) state.peltHistory.shift();
    }
    drawChart("chart-pelt", [
      { color: "#22d3ee", get: p => p.u0 },
      { color: "#10b981", get: p => p.u1 },
      { color: "#f59e0b", get: p => p.u2 },
    ], { minY: 0, maxY: 1024, dec: 0, points: state.peltHistory });
  }

  const em = sched.em || [];
  if ($("tbl-em") && em.length) {
    const totRes = em.reduce((acc, x) => acc + (x.residency_10ms || 0), 0) || 1;
    $("tbl-em").innerHTML = em.map(x => {
      const pct = ((x.residency_10ms || 0) * 100 / totRes);
      return `<tr>
        <td>${(x.freq_khz / 1000).toFixed(0)} MHz</td>
        <td>${x.power_mw ? x.power_mw + " mW" : "--"}</td>
        <td>${x.cost || "--"}</td>
        <td><span class="res-bar"><span class="res-fill" style="width:${Math.min(100, pct).toFixed(0)}%"></span></span>${pct.toFixed(1)}%</td>
      </tr>`;
    }).join("");
  }

  renderBench(env.bench);
  renderPerfetto(env.perfetto);
  renderBatteryStats(env.batterystats);
  renderDozeAndJobs(pw, env.jobs);
  renderDevPm(env.devpm);
  renderDiagAndBlackbox(env.diag, env.blackbox);

  // 数据表格
  const aud = (env.audit && env.audit.kernel_wakeup_sources) || [];
  $("tbl-audit").innerHTML = aud.slice(0, 8).map(w => `<tr>
    <td>${esc(w.name)}</td><td>${w.active_since_ms > 0 ? "持锁中" : w.active_count + "次"}</td>
    <td>${w.event_count}</td><td>${w.total_time_ms}</td><td>${w.max_time_ms}</td>
  </tr>`).join("");

  const evs = (env.events || []).slice().reverse();
  $("tbl-events").innerHTML = evs.map(e => `<tr>
    <td>${(e.boot_ms / 1000).toFixed(1)}</td><td>${esc(TAG_ZH[e.tag] || e.tag)}</td><td>${esc(e.detail)}</td>
  </tr>`).join("");

  const ms = (env.m0_samples || []).slice().reverse();
  $("tbl-m0").innerHTML = ms.map(s => `<tr class="${(s.flags & 2) ? 'badge-alert' : ''}">
    <td>${s.tick_s}s</td><td>${s.temp_raw}</td><td>${(s.temp_mc / 1000).toFixed(1)}</td><td>${esc(formatM0Flags(s.flags))}</td>
  </tr>`).join("");

  const sl = (env.sleeps || []).slice().reverse();
  $("tbl-sleeps").innerHTML = sl.map(c => `<tr>
    <td>#${c.seq}</td><td>${c.duration_ms}</td><td>${c.m0_before}→${c.m0_after}</td>
    <td>${c.drained}</td><td>${c.result === 0 ? "成功" : "失败(" + c.result + ")"}</td>
  </tr>`).join("");
}

function renderBench(bench) {
  const badge = $("bench-badge");
  const box = $("bench-report");
  if (!bench || !badge || !box) return;

  if (bench.running) {
    badge.textContent = `压测运行中: ${bench.mode.toUpperCase()}`;
    badge.className = "pill state-thermal";
    box.innerHTML = `<div class="muted-note">正在开发板执行真实硬件压测 <b>${bench.mode.toUpperCase()}</b>，请观察左侧每核 PELT util_avg 爬坡与顶部主频/电压/温度实时变化...</div>`;
    return;
  }
  badge.textContent = bench.result ? `上次完成: ${bench.result.mode.toUpperCase()}` : "压测引擎空闲";
  badge.className = "pill " + (bench.result ? "online" : "");

  if (bench.error) {
    box.innerHTML = `<div class="badge-alert">压测异常: ${esc(bench.error)}</div>`;
    return;
  }
  const r = bench.result;
  if (!r) return;

  if (r.mode === "burn" && r.summary) {
    const s = r.summary;
    box.innerHTML = `
      <div class="bench-summary">
        <div class="bench-kv">起始结温 <b>${(s.start_temp_mc/1000).toFixed(2)}°C</b></div>
        <div class="bench-kv">峰值结温 <b>${(s.peak_temp_mc/1000).toFixed(2)}°C</b> (+${(s.temp_rise_mc/1000).toFixed(2)}°C)</div>
        <div class="bench-kv">峰值频率 <b>${(s.peak_freq_khz/1000).toFixed(0)} MHz</b> (${(s.peak_vdd_uv/1000).toFixed(1)} mV)</div>
        <div class="bench-kv">峰值 PELT <b>${s.peak_pelt_util}/1024</b></div>
        <div class="bench-kv">浮点算力 <b>${s.fp_mops} MOPS</b></div>
        <div class="bench-kv">DDR 带宽 <b>${s.ddr_mbps} MB/s</b></div>
      </div>
      <table><thead><tr><th>时刻(s)</th><th>主频(MHz)</th><th>电压(mV)</th><th>结温(°C)</th><th>PELT CPU0/1/2</th></tr></thead>
      <tbody>${(r.samples || []).filter((_, i) => i % 2 === 0).map(x => `<tr>
        <td>${(x.t_ms/1000).toFixed(1)}</td><td>${(x.freq_khz/1000).toFixed(0)}</td>
        <td>${(x.vdd_uv/1000).toFixed(1)}</td><td>${(x.temp_mc/1000).toFixed(2)}</td>
        <td>${x.util.join(" / ")}</td>
      </tr>`).join("")}</tbody></table>`;
  } else if (r.mode === "pelt" && r.runs) {
    const r0 = r.runs[0];
    const r1 = r.runs[1];
    box.innerHTML = `
      <div class="bench-summary">
        <div class="bench-kv">schedutil 估算能耗 <b>${r0 ? r0.est_energy_mj : "--"} mJ</b></div>
        ${r1 ? `<div class="bench-kv">ondemand 估算能耗 <b>${r1.est_energy_mj} mJ</b></div>` : ""}
      </div>
      <table><thead><tr><th>方波占空比</th><th>PELT 理论值</th><th>schedutil 实测 util / 主频</th>${r1 ? "<th>ondemand 实测 util / 主频</th>" : ""}</tr></thead>
      <tbody>${(r0.stages || []).map((st, idx) => {
        const s1 = r1 && r1.stages ? r1.stages[idx] : null;
        return `<tr>
          <td>${st.duty}%</td><td>${st.theory_util}</td>
          <td>${st.measured_util} / ${(st.avg_freq_khz/1000).toFixed(0)} MHz</td>
          ${s1 ? `<td>${s1.measured_util} / ${(s1.avg_freq_khz/1000).toFixed(0)} MHz</td>` : ""}
        </tr>`;
      }).join("")}</tbody></table>`;
  } else if (r.mode === "cfs") {
    const il = r.idle_latency || {}, ll = r.loaded_latency || {}, ft = r.ftrace || {};
    box.innerHTML = `
      <div class="bench-summary">
        <div class="bench-kv">空载 P50/P99 <b>${il.p50_us}/${il.p99_us} µs</b></div>
        <div class="bench-kv">满载 P50/P99/Max <b>${ll.p50_us}/${ll.p99_us}/${ll.max_us} µs</b></div>
        <div class="bench-kv">内核切换 <b>${ft.sched_switches}</b> 次</div>
        <div class="bench-kv">跨核迁移 <b>${ft.sched_migrates}</b> 次</div>
      </div>
      <table><thead><tr><th>CFS nice 档位</th><th>内核权重</th><th>理论占比</th><th>实测 CPU 占比</th><th>运行 / 等待(ms)</th></tr></thead>
      <tbody>${(r.nice_fairness || []).map(x => `<tr>
        <td>nice ${x.nice}</td><td>${x.weight}</td><td>${x.theory_pct}%</td>
        <td><b>${x.actual_pct}%</b></td><td>${x.run_ms} / ${x.wait_ms}</td>
      </tr>`).join("")}</tbody></table>`;
  } else if (r.mode === "uclamp") {
    const nameMap = {
      baseline_15pct: "基线 15% 负载 (无夹紧)",
      boost_uclamp_min_768: "提频保护 15% (uclamp_min=768)",
      cap_uclamp_max_128_100pct: "后台封顶 100% (uclamp_max=128)",
    };
    box.innerHTML = `
      <table><thead><tr><th>实验阶段 (schedutil)</th><th>uclamp</th><th>实测 PELT</th><th>平均主频</th><th>电压 / 功耗</th></tr></thead>
      <tbody>${(r.phases || []).map(p => `<tr>
        <td>${esc(nameMap[p.label] || p.label)}</td>
        <td>[${p.uclamp_min}, ${p.uclamp_max}] ${p.syscall_ok ? "✓" : "✗"}</td>
        <td>${p.avg_pelt_util}</td>
        <td><b>${(p.avg_freq_khz/1000).toFixed(0)} MHz</b></td>
        <td>${(p.avg_vdd_uv/1000).toFixed(1)}mV / ${p.avg_pw_mw}mW</td>
      </tr>`).join("")}</tbody></table>`;
  } else if (r.mode === "race" && r.points) {
    const pts = r.points;
    const bestE = pts.reduce((a, b) => (a.total_mj < b.total_mj ? a : b), pts[0]);
    const bestEdp = pts.reduce((a, b) => (a.edp < b.edp ? a : b), pts[0]);
    box.innerHTML = `
      <div class="bench-summary">
        <div class="bench-kv">最低窗口总能耗 <b>${esc(bestE.label)} (${bestE.total_mj} mJ)</b></div>
        <div class="bench-kv">最优 EDP <b>${esc(bestEdp.label)} (${bestEdp.edp})</b></div>
        <div class="bench-kv">统一观测窗口 <b>${r.window_ms} ms</b></div>
      </div>
      <table><thead><tr><th>配置档位</th><th>电压(mV)</th><th>耗时(ms)</th><th>活跃 / 总能耗(mJ)</th><th>EDP</th></tr></thead>
      <tbody>${pts.map(p => `<tr>
        <td><b>${esc(p.label)}</b></td><td>${(p.vdd_uv/1000).toFixed(1)}</td>
        <td>${p.time_ms}</td><td>${p.active_mj} / <b>${p.total_mj}</b></td>
        <td>${p.edp}</td>
      </tr>`).join("")}</tbody></table>`;
  }
}

function renderPerfetto(pf) {
  const badge = $("pf-badge");
  const box = $("pf-summary");
  if (!pf || !badge || !box) return;

  const busy = !!pf.running;
  for (const id of ["btn-pf-full", "btn-pf-power", "btn-pf-custom"]) {
    if ($(id)) $(id).disabled = busy;
  }

  if (busy) {
    const elapsed = Math.max(0, Math.floor((Date.now() / 1000) - (pf.started_ts || Date.now() / 1000)));
    const modeZh = pf.mode === "power" ? "轻量功耗/跨深睡" : "全量调度+功耗";
    badge.textContent = `录制中: ${modeZh} (${elapsed}/${pf.duration_s}s · 已暂停ADB轮询)`;
    badge.className = "pill state-pending";
    box.innerHTML = `<div class="muted-note">正在开发板内核内存环中无干扰录制 <b>${modeZh} (${pf.duration_s}s)</b>... 录制期间已暂停 Web ADB 轮询，可配合压测、切档或进入 OP-TEE 深睡，结束后自动拉回并封装为原生 <code>.perfetto-trace</code>。</div>`;
    return;
  }

  if (pf.error) {
    badge.textContent = "录制失败";
    badge.className = "pill state-thermal";
    box.innerHTML = `<div class="badge-alert">Perfetto 录制异常: ${esc(pf.error)}</div>`;
    return;
  }

  const s = pf.summary;
  if (!s) {
    badge.textContent = "待命（平时 0 开销）";
    badge.className = "pill";
    return;
  }

  const szStr = s.bytes >= 1048576 ? `${(s.bytes / 1048576).toFixed(2)} MB` : `${(s.bytes / 1024).toFixed(1)} KB`;
  const modeZh = s.mode === "power" ? "轻量功耗/跨深睡" : "全量调度+功耗";
  badge.textContent = `已就绪: ${modeZh} · ${szStr} (${esc(pf.filename || "")})`;
  badge.className = "pill online";

  const ev = s.events || {};
  const cpus = s.per_cpu || [];
  const topT = (s.top_threads || []).slice(0, 6);
  const topI = (s.top_irqs || []).slice(0, 5);
  box.innerHTML = `
    <div class="bench-summary">
      <div class="bench-kv">文件体积 <b>${szStr}</b></div>
      <div class="bench-kv">有效跨度 <b>${s.duration_s}s</b></div>
      <div class="bench-kv">Ftrace 包 <b>${s.ftrace_bundles}</b></div>
      <div class="bench-kv">进程树 <b>${s.process_count}</b></div>
      <div class="bench-kv">sched_switch <b>${ev.sched_switch || 0}</b></div>
      <div class="bench-kv">sched_waking <b>${ev.sched_waking || 0}</b></div>
      <div class="bench-kv">cpu_idle <b>${ev.cpu_idle || 0}</b></div>
      <div class="bench-kv">cpu_freq <b>${ev.cpu_frequency || 0}</b></div>
      <div class="bench-kv">IRQ <b>${ev.irq_handler_entry || 0}</b></div>
      <div class="bench-kv">suspend/resume <b>${ev.suspend_resume || 0}</b></div>
      <div class="bench-kv">wakeup_src <b>${ev.wakeup_source_activate || 0}</b></div>
      <div class="bench-kv">dev_pm/rpm <b>${(ev.device_pm_callback_start || 0) + (s.rpm_events || 0)}</b></div>
      <div class="bench-kv">LPOS 轨道点 <b>${s.track_events || 0}</b></div>
      ${s.unparsed_lines ? `<div class="bench-kv badge-alert">未解析行 <b>${s.unparsed_lines}</b></div>` : ""}
    </div>
    <div class="split-2">
      <table>
        <thead><tr><th>核心</th><th>调频次数</th><th>最小/加权均/最大(MHz)</th><th>进/出 Idle(WFI)</th></tr></thead>
        <tbody>${cpus.map(c => `<tr>
          <td><b>CPU${c.cpu}</b></td><td>${c.freq_changes}</td>
          <td>${c.freq_changes ? `${c.min_mhz} / ${c.avg_mhz} / ${c.max_mhz}` : "--"}</td>
          <td>${c.idle_enter} / ${c.idle_exit}</td>
        </tr>`).join("")}</tbody>
      </table>
      <table>
        <thead><tr><th>${topT.length ? "Top 活跃线程 (sched_switch)" : "Top 硬件中断 / 唤醒源"}</th><th>次数</th></tr></thead>
        <tbody>${(topT.length
          ? topT.map(x => `<tr><td>${esc(x.comm)}</td><td>${x.switches}</td></tr>`)
          : (topI.length ? topI : (s.top_wakeup_sources || [])).map(x => `<tr><td>${esc(x.name)}</td><td>${x.count}</td></tr>`)
        ).join("") || `<tr><td colspan="2" style="color:var(--muted)">轻量功耗模式未采集线程切换（开销 &lt;0.5%）</td></tr>`}</tbody>
      </table>
    </div>`;
}

function renderBatteryStats(bs) {
  if (!bs || !$("tbl-bs")) return;
  if ($("bs-totals")) {
    $("bs-totals").textContent =
      `窗口: ${bs.window_s ?? "--"}s | 总能耗: ${bs.total_energy_mj ?? "--"} mJ (动态 ${bs.cpu_energy_mj ?? "--"} mJ)`;
  }
  if ($("bs-diag") && bs.diagnosis_zh) {
    $("bs-diag").textContent = bs.diagnosis_zh;
  }
  const wls = bs.wakelock_blame || [];
  if ($("bs-wl-blame")) {
    $("bs-wl-blame").textContent = wls.length
      ? "唤醒锁持锁累计: " + wls.map(w => `${w.name}(${(w.hold_ms/1000).toFixed(1)}s)`).join(" · ")
      : "唤醒锁耗电归责: 当前统计窗口内无异常持锁";
  }
  const procs = bs.procs || [];
  $("tbl-bs").innerHTML = procs.length
    ? procs.map(p => `<tr>
        <td>${p.pid}</td>
        <td><b>${esc(p.comm)}</b>${p.alive ? "" : " <small>(已退出)</small>"}</td>
        <td>${p.cpu_ms}</td>
        <td>${p.cpu_pct}%</td>
        <td>${p.ctxt_switches}</td>
        <td>${p.vm_rss_kb}</td>
        <td><span class="res-bar"><span class="res-fill" style="width:${Math.min(100, Math.round(p.share_pct || 0))}%"></span></span>${p.energy_mj} mJ (${p.share_pct}%)</td>
      </tr>`).join("")
    : `<tr><td colspan="7" style="color:var(--muted);text-align:center;">正在累计进程 CPU 与动态能耗样本...</td></tr>`;
}

function renderDozeAndJobs(pw, jobsData) {
  const dz = (pw && pw.doze) || {};
  const st = (pw && pw.state) || "ACTIVE";
  if ($("doze-meta")) {
    $("doze-meta").textContent =
      `下次深睡退避: ${dz.next_sleep_s ?? "--"}s | 自动深睡: ${dz.auto_cycles ?? 0}次 | 拦截: ${dz.blocked_cnt ?? 0}次`;
  }
  document.querySelectorAll("#doze-stepper .doze-step").forEach(el => {
    el.classList.toggle("active", el.dataset.st === st);
  });

  const jd = jobsData || {};
  const jsum = (pw && pw.jobs) || jd;
  if ($("job-kpi")) {
    const batches = jsum.total_batches ?? 0;
    const runs = jsum.total_job_runs ?? 0;
    const saved = jsum.coalesced_saved ?? 0;
    const pct = jsum.wakeup_saving_pct ?? 0;
    $("job-kpi").textContent = `批量唤醒 ${batches}次 / 执行 ${runs}次任务 (省 ${saved}次, ${pct}%)`;
  }
  const list = jd.jobs || [];
  if ($("tbl-jobs")) {
    $("tbl-jobs").innerHTML = list.length
      ? list.map(j => `<tr>
          <td><b>${esc(j.name)}</b></td>
          <td>${esc(j.action)}</td>
          <td>${j.interval_s}s / ±${j.flex_s}s</td>
          <td>${j.run_count} / ${j.coalesced_runs}</td>
          <td>${(j.next_deadline_ms / 1000).toFixed(0)}s${j.in_flex ? " (弹性窗内)" : ""}</td>
          <td><button class="btn btn-outline btn-xs" data-job="${esc(j.name)}" onclick="jobDel(this.dataset.job)">删</button></td>
        </tr>`).join("")
      : `<tr><td colspan="6" style="color:var(--muted);text-align:center;">暂无定时任务，点击上方「添加 30s/60s/90s 示例任务」体验合并唤醒</td></tr>`;
  }
}

function renderDevPm(dpm) {
  if (!dpm || !$("tbl-devpm")) return;
  const wm = dpm.wakeup_matrix || {};
  if ($("wk-m0")) {
    $("wk-m0").textContent = `M0 GPIO0_B7: ${wm.m0_gpio0_b7 === "enabled" ? "已武装" : "离线"}`;
    $("wk-m0").className = "pill " + (wm.m0_gpio0_b7 === "enabled" ? "online" : "offline");
  }
  if ($("btn-wk-usb")) {
    const en = wm.usb_phy === "enabled";
    $("btn-wk-usb").textContent = `USB0/1 硬件唤醒: ${en ? "已开启" : "已关闭"}`;
    $("btn-wk-usb").className = "btn btn-xs " + (en ? "btn-primary" : "btn-outline");
  }
  if ($("btn-wk-uart")) {
    const en = wm.uart0 === "enabled";
    $("btn-wk-uart").textContent = `UART0 串口唤醒: ${en ? "已开启" : "已关闭"}`;
    $("btn-wk-uart").className = "btn btn-xs " + (en ? "btn-primary" : "btn-outline");
  }
  if ($("btn-eth-autodown")) {
    const en = !!dpm.eth_eco_autodown;
    $("btn-eth-autodown").textContent = `ECO无网线自动休眠: ${en ? "开" : "关"}`;
    $("btn-eth-autodown").className = "btn btn-xs " + (en ? "btn-ok" : "btn-outline");
  }
  const devs = dpm.devices || [];
  const eth = devs.find(x => x.id === "eth0");
  if ($("eth0-badge") && eth && eth.net) {
    const n = eth.net;
    const cLabel = n.carrier === true ? (n.speed_mbps + "Mbps") : (n.carrier === false ? "未插网线" : "载波未知");
    $("eth0-badge").textContent = `eth0: ${n.up ? "UP" : "DOWN"} · ${cLabel}${n.ip ? " (" + n.ip + ")" : ""}`;
    $("eth0-badge").className = "pill " + (n.up && n.carrier === true ? "online" : (n.up ? "state-active" : "state-eco"));
  }
  const stZh = { active: "运行中 (active)", suspended: "已休眠 (suspended)", unsupported: "运行期常开 (仅深睡挂起)" };
  $("tbl-devpm").innerHTML = devs.length
    ? devs.map(d => {
        let extra = "";
        if (d.id === "eth0" && d.net) {
          const lnk = d.net.carrier === true
            ? `${d.net.speed_mbps > 0 ? d.net.speed_mbps + "M" : "LINK"}`
            : (d.net.carrier === false ? "NO-LINK" : "UNKNOWN");
          extra = ` <small style="color:var(--muted)">[${d.net.up ? "UP" : "DOWN"}/${lnk}${d.net.eee ? "/EEE" : ""}${d.net.autodown_by_lpos ? "/自动休眠" : ""}]</small>`;
        } else if (d.id === "usb_host1") {
          const delayStr = d.autosuspend_ms >= 0 ? `, 挂起${d.autosuspend_ms}ms` : "";
          extra = ` <small style="color:var(--muted)">[已接 ${dpm.usb_host_attached || 0} 个外设${delayStr}]</small>`;
        } else if (d.id === "usb_otg0") {
          extra = ` <small style="color:var(--muted)">[ADB 通信中]</small>`;
        }
        let btns = "";
        if (d.present && d.has_runtime_pm) {
          const next = d.control === "auto" ? "on" : "auto";
          btns += `<button class="btn btn-outline btn-xs" onclick="devpmSet('${d.id}','${next}')">切${next}</button> `;
        }
        if (d.present && d.id === "eth0" && d.net) {
          const act = d.net.up ? "down" : "up";
          btns += `<button class="btn btn-primary btn-xs" onclick="devpmSet('eth0','${act}')">${d.net.up ? "下电" : "上电"}</button>`;
        }
        const pct = Math.min(100, Math.max(0, d.residency_pct || 0));
        let stText = d.present ? (stZh[d.runtime_status] || d.runtime_status) : "--";
        let stColor = d.runtime_status === "suspended" ? "var(--emerald)" : "var(--cyan)";
        if (d.present && d.id === "eth0" && d.net && !d.net.up) {
          stText = "接口已下电 (DOWN · PHY停机)";
          stColor = "var(--emerald)";
        }
        return `<tr>
          <td><b>${esc(d.id)}</b></td>
          <td>${esc(d.label)}${extra}</td>
          <td>${d.present ? d.control : "未探测"}</td>
          <td style="color:${stColor}">${stText}</td>
          <td><span class="res-bar"><span class="res-fill" style="width:${pct.toFixed(0)}%;background:var(--emerald)"></span></span>${pct.toFixed(1)}% (${(d.susp_ms/1000).toFixed(0)}s)</td>
          <td>${d.wakeup === "enabled" ? '<span class="emerald">enabled</span>' : d.wakeup}</td>
          <td>${btns || "--"}</td>
        </tr>`;
      }).join("")
    : `<tr><td colspan="7" style="color:var(--muted);text-align:center;">正在探测板载外设 Runtime PM 状态...</td></tr>`;
}

function renderDiagAndBlackbox(diag, bb) {
  if (diag && $("diag-status-badge")) {
    const st = diag.status || "OK";
    const badge = $("diag-status-badge");
    badge.textContent = `诊断状态: ${st}${diag.storm_count ? " (历史风暴 " + diag.storm_count + "次)" : ""}`;
    badge.className = "pill " + (st === "CRITICAL" ? "state-thermal" : (st === "WARN" ? "state-pending" : "online"));

    const ab = $("diag-alerts");
    const alerts = diag.alerts || [];
    if (alerts.length) {
      ab.className = "diag-banner " + (st === "CRITICAL" ? "crit" : "warn");
      ab.innerHTML = alerts.map(a => `<div><b>[${esc(a.type)}]</b> ${esc(a.summary_zh)} — <small>${esc(a.suggestion_zh)}</small></div>`).join("");
    } else {
      ab.className = "diag-banner ok";
      ab.textContent = `60 秒滑动差分基线正常：当前整机中断 ${diag.irq_rate_now ?? 0}/秒 (基线 ${diag.irq_rate_baseline ?? 0}/秒)，无唤醒风暴与休眠失败。`;
    }

    const irqs = diag.top_irqs || [];
    if ($("tbl-diag-irq")) {
      $("tbl-diag-irq").innerHTML = irqs.length
        ? irqs.map(x => `<tr><td>${esc(x.irq)}</td><td>${esc(x.name)}</td><td>${x.rate_s}/s</td><td>${x.delta_60s}</td></tr>`).join("")
        : `<tr><td colspan="4" style="color:var(--muted);text-align:center;">正在累计 60 秒中断差分基线...</td></tr>`;
    }
  }

  if (bb && $("tbl-bb")) {
    if ($("bb-meta")) {
      $("bb-meta").textContent = `BlackBox 飞行记录仪: 内存预故障环 ${bb.ring_frames ?? 0}/30 秒 | 已落盘 ${bb.count ?? 0}/10 份 (${bb.dir || "--"})`;
    }
    const list = bb.bundles || [];
    $("tbl-bb").innerHTML = list.length
      ? list.map(b => `<tr>
          <td>#${b.id}</td>
          <td><b>${esc(b.reason)}</b></td>
          <td>${esc(b.filename)}</td>
          <td>${b.size_bytes} B</td>
          <td><button class="btn btn-primary btn-xs" onclick="bbShow(${b.id})">查看</button></td>
        </tr>`).join("")
      : `<tr><td colspan="5" style="color:var(--muted);text-align:center;">暂无故障冻结包（触发故障或点击「立即冻结当前 30 秒现场」生成）</td></tr>`;
  }
}

// ---- Host-side power analysis panel --------------------------------------
function renderAnalysis(a) {
  if (!$("analysis-panel")) return;
  if (!a || typeof a !== "object") {
    $("analysis-meta").textContent = "分析数据暂不可用";
    return;
  }
  const p = a.power || {}, lo = a.load || {}, sl = a.sleep || {}, rg = a.regression || {};
  $("analysis-meta").textContent = `样本: ${a.samples ?? "--"} | 窗口: ${a.window_s ?? "--"}s`;
  $("an-avg").textContent = `${p.avg_mw ?? "--"} mW`;
  $("an-peak").textContent = `${p.peak_mw ?? "--"} mW`;
  $("an-energy").textContent = `${p.est_energy_mj ?? "--"} mJ`;
  $("an-util").textContent = `${lo.avg_util_pct ?? "--"} %`;
  $("an-idle").textContent = `${lo.idle_residency_pct ?? "--"} %`;
  $("an-sleep-ratio").textContent = `${sl.deep_sleep_ratio_pct ?? "--"} %`;
  $("an-sleep").textContent = `${sl.success ?? 0} 成功 / ${sl.failed ?? 0} 失败`;
  const reg = num(rg.ratio, 0);
  $("an-regression").textContent = reg > 0 ? `${((reg - 1) * 100).toFixed(0)}% vs 基线` : "--";
  $("an-regression").style.color = reg >= 1.15 ? "var(--rose)" : "var(--emerald)";

  const idlePct = Math.min(100, num(lo.idle_residency_pct, 0));
  $("an-idle-bar").style.width = idlePct + "%";
  $("an-idle-bar-txt").textContent = `${lo.idle_residency_pct ?? "--"}%`;
  const sleepPct = Math.min(100, num(sl.deep_sleep_ratio_pct, 0));
  $("an-sleep-bar").style.width = sleepPct + "%";
  $("an-sleep-bar-txt").textContent = `${sl.deep_sleep_ratio_pct ?? "--"}%`;

  const alerts = a.alerts || [];
  const ab = $("analysis-alerts");
  if (!alerts.length) {
    ab.className = "diag-banner ok";
    ab.textContent = "基线正常：未检出高功率、低空闲驻留、低深睡占比、深睡失败或功耗回归告警。";
  } else {
    const worst = alerts.some(x => x.level === "critical");
    ab.className = "diag-banner " + (worst ? "crit" : "warn");
    ab.innerHTML = alerts.map(x =>
      `<div><b>[${esc(x.level)}]</b> ${esc(x.message_zh)}${x.suggestion_zh ? ` — <small>${esc(x.suggestion_zh)}</small>` : ""}</div>`
    ).join("");
  }

  const procs = a.top_procs || [];
  $("tbl-an-procs").innerHTML = procs.length
    ? procs.map(p => `<tr>
        <td>${p.pid}</td><td><b>${esc(p.comm)}</b>${p.alive ? "" : " <small>(已退出)</small>"}</td>
        <td>${p.cpu_ms}</td><td>${p.cpu_pct}%</td><td>${p.energy_mj}</td><td>${p.share_pct}%</td>
      </tr>`).join("")
    : `<tr><td colspan="6" style="color:var(--muted);text-align:center;">暂无进程能耗归因样本</td></tr>`;

  const wks = a.top_wakeups || [];
  $("tbl-an-wakeups").innerHTML = wks.length
    ? wks.map(w => `<tr>
        <td>${esc(w.name)}</td><td>${w.delta_events_60s ?? 0}</td>
        <td>${w.total_time_ms ?? 0}</td><td>${w.event_count ?? 0}</td>
      </tr>`).join("")
    : `<tr><td colspan="4" style="color:var(--muted);text-align:center;">暂无唤醒源归因样本</td></tr>`;

  // v3.3.0 daemon snapshot sections (powerd / evidence / guard / observer), degrade gracefully.
  const pd = a.powerd || {}, ev2 = a.evidence || {}, gd2 = a.guard || {}, ob2 = a.observer || {};
  const wk2 = pd.wakeup || {};
  const dash = v => (v === null || v === undefined || v === "" ? "--" : v);
  const setKv = (id, val) => { if ($(id)) $(id).textContent = dash(val); };
  setKv("an-wake-ticks", wk2.total_ticks);
  setKv("an-wake-split", `${wk2.timer_wakes ?? "--"}/${wk2.ipc_wakes ?? "--"}/${wk2.signal_wakes ?? "--"}/${wk2.timeout_wakes ?? "--"}`);
  setKv("an-doze-windows", pd.doze_idle_windows);
  setKv("an-cap", pd.power_cap_max_khz ? `${pd.power_cap_max_khz} kHz` : "不限");
  setKv("an-poll", pd.poll_period_ms ? `${pd.poll_period_ms} ms` : "--");
  setKv("an-ev-idle", ev2.idle_frac_pct !== undefined ? `${ev2.idle_frac_pct} %` : "--");
  const topF = num(ev2.top_freq_khz, 0);
  setKv("an-ev-topfreq", topF > 0 ? `${(topF / 1000).toFixed(0)} MHz · 驻留 ${ev2.top_freq_residency_pct ?? "--"}%` : "--");
  setKv("an-ev-softirq", ev2.softirq_rate_s);
  setKv("an-guard-ewma", gd2.power_ewma_mw !== undefined ? `${gd2.power_ewma_mw} mW` : "--");
  const gAl = gd2.alert_count ?? 0;
  const gAlEl = $("an-guard-alerts");
  if (gAlEl) {
    gAlEl.textContent = gAl > 0 ? `${gAl} 条` : "0";
    gAlEl.style.color = gAl > 0 ? "var(--rose)" : "var(--emerald)";
  }
  setKv("an-wal", ob2.wal_pending !== undefined ? `${ob2.wal_pending} / ${ob2.wal_syncs}` : "--");
  setKv("an-skip", ob2.bs_skipped_idle !== undefined ? `${ob2.bs_skipped_idle} / ${ob2.sched_skipped_idle}` : "--");
}

// Read-only CLI proxy result viewer (no write actions exposed).
async function loadCtl(cmd, args) {
  const out = $("an-ctl-out");
  if (!out) return;
  out.textContent = `正在获取 ${cmd} ...`;
  try {
    const q = new URLSearchParams({ cmd });
    (args || []).forEach(a => q.append("arg", a));
    const r = await fetch("/api/ctl?" + q.toString());
    const d = await r.json();
    if (!d.ok) {
      out.textContent = `[失败] ${esc(d.error || "未知错误")}`;
      return;
    }
    if (d.text !== undefined) {
      out.textContent = d.text || "(空输出)";
      return;
    }
    const inner = d.evidence || d.guard || d.observer ||
      (d.power_cap_max_khz !== undefined ? d : d);
    out.textContent = JSON.stringify(inner, null, 2);
  } catch (e) {
    out.textContent = `[异常] ${esc(String(e))}`;
  }
}

async function refreshAnalysis() {
  try {
    const r = await fetch("/api/analysis");
    const d = await r.json();
    if (d && d.ok) renderAnalysis(d.analysis);
  } catch (_) { /* keep last rendered state */ }
}

let analysisTimer = null;

async function init() {
  try {
    const h = await fetch("/api/history").then(r => r.json());
    if (h.ok && Array.isArray(h.points)) state.history = h.points;
  } catch (_) {}

  refreshAnalysis();
  analysisTimer = setInterval(refreshAnalysis, 5000);

  const es = new EventSource("/api/stream");
  es.onmessage = (ev) => {
    try { render(JSON.parse(ev.data)); } catch (_) {}
  };
  es.onerror = () => {
    $("conn-badge").textContent = "实时流重连中...";
    $("conn-badge").className = "pill offline";
  };
  // Stop the analysis poll when the EventSource dies (browser tears the page down otherwise).
  window.addEventListener("beforeunload", () => {
    if (analysisTimer) clearInterval(analysisTimer);
  });
}
init();
