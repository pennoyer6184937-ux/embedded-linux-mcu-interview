#!/usr/bin/env python3
"""
Generate a 100% self-contained offline HTML multimodal replay viewer
from an RK3568 Edge Recorder event bundle directory (manifest.json + imu_window.csv + frames/*.jpg).
"""

import base64
import csv
import json
import os
import sys
from pathlib import Path


HTML_TEMPLATE = r"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8" />
<meta name="viewport" content="width=device-width, initial-scale=1.0" />
<title>RK3568 Multimodal Event Replay — Event #__EVENT_ID__</title>
<style>
  :root {
    --bg: #0b1120;
    --panel: #111827;
    --panel-2: #1e293b;
    --border: #334155;
    --text: #e2e8f0;
    --muted: #94a3b8;
    --cyan: #38bdf8;
    --amber: #f59e0b;
    --red: #ef4444;
    --green: #22c55e;
  }
  * { box-sizing: border-box; margin: 0; padding: 0; }
  body {
    background: var(--bg);
    color: var(--text);
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", "Microsoft YaHei", sans-serif;
    padding: 16px 20px 24px;
    line-height: 1.4;
  }
  .header {
    display: flex;
    flex-wrap: wrap;
    justify-content: space-between;
    align-items: center;
    gap: 12px;
    background: var(--panel);
    border: 1px solid var(--border);
    border-radius: 12px;
    padding: 14px 18px;
    margin-bottom: 14px;
  }
  .title-wrap h1 {
    font-size: 18px;
    font-weight: 700;
    letter-spacing: 0.3px;
  }
  .title-wrap .sub {
    font-size: 12px;
    color: var(--muted);
    margin-top: 3px;
  }
  .badges {
    display: flex;
    flex-wrap: wrap;
    gap: 8px;
  }
  .badge {
    background: var(--panel-2);
    border: 1px solid var(--border);
    border-radius: 8px;
    padding: 5px 10px;
    font-size: 12px;
    font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace;
  }
  .badge strong { color: var(--cyan); }
  .badge.alert strong { color: var(--red); }

  .grid {
    display: grid;
    grid-template-columns: minmax(340px, 1.05fr) minmax(380px, 1.25fr);
    gap: 14px;
  }
  @media (max-width: 960px) {
    .grid { grid-template-columns: 1fr; }
  }
  .card {
    background: var(--panel);
    border: 1px solid var(--border);
    border-radius: 12px;
    padding: 14px;
    display: flex;
    flex-direction: column;
    gap: 10px;
  }
  .card-title {
    display: flex;
    justify-content: space-between;
    align-items: center;
    font-size: 13px;
    font-weight: 600;
    color: #cbd5e1;
  }
  .stage {
    position: relative;
    background: #020617;
    border-radius: 10px;
    overflow: hidden;
    border: 1px solid #1e293b;
    aspect-ratio: 4 / 3;
    display: flex;
    align-items: center;
    justify-content: center;
  }
  .stage img {
    width: 100%;
    height: 100%;
    object-fit: contain;
    display: block;
  }
  .hud-top {
    position: absolute;
    top: 10px;
    left: 10px;
    right: 10px;
    display: flex;
    justify-content: space-between;
    pointer-events: none;
  }
  .hud-pill {
    background: rgba(2, 6, 23, 0.78);
    backdrop-filter: blur(4px);
    border: 1px solid rgba(148, 163, 184, 0.3);
    border-radius: 6px;
    padding: 4px 8px;
    font-size: 12px;
    font-family: ui-monospace, Consolas, monospace;
  }
  .hud-pill.pre { border-color: rgba(56, 189, 248, 0.6); color: #7dd3fc; }
  .hud-pill.post { border-color: rgba(239, 68, 68, 0.8); color: #fca5a5; background: rgba(127, 29, 29, 0.78); }

  .filmstrip {
    display: flex;
    gap: 6px;
    overflow-x: auto;
    padding-bottom: 4px;
  }
  .thumb {
    flex: 0 0 auto;
    width: 72px;
    cursor: pointer;
    border-radius: 6px;
    border: 2px solid transparent;
    overflow: hidden;
    background: #020617;
    transition: border-color 0.12s, transform 0.12s;
  }
  .thumb:hover { transform: translateY(-1px); }
  .thumb.active { border-color: var(--cyan); }
  .thumb.post-thumb { border-bottom-color: rgba(239, 68, 68, 0.55); }
  .thumb img { width: 100%; height: 48px; object-fit: cover; display: block; }
  .thumb .cap {
    font-size: 10px;
    text-align: center;
    padding: 2px 0;
    color: var(--muted);
    font-family: ui-monospace, Consolas, monospace;
  }

  .chart-wrap {
    position: relative;
    background: #020617;
    border: 1px solid #1e293b;
    border-radius: 10px;
    padding: 8px;
  }
  canvas {
    width: 100%;
    height: 310px;
    display: block;
    cursor: crosshair;
  }
  .legend {
    display: flex;
    flex-wrap: wrap;
    gap: 14px;
    font-size: 12px;
    color: var(--muted);
  }
  .dot {
    display: inline-block;
    width: 10px;
    height: 10px;
    border-radius: 50%;
    margin-right: 5px;
    vertical-align: -1px;
  }

  .readouts {
    display: grid;
    grid-template-columns: repeat(3, 1fr);
    gap: 8px;
  }
  .metric {
    background: var(--panel-2);
    border: 1px solid var(--border);
    border-radius: 8px;
    padding: 8px 10px;
  }
  .metric .k { font-size: 11px; color: var(--muted); }
  .metric .v {
    font-size: 16px;
    font-weight: 700;
    font-family: ui-monospace, Consolas, monospace;
    margin-top: 2px;
  }

  .controls {
    margin-top: 14px;
    background: var(--panel);
    border: 1px solid var(--border);
    border-radius: 12px;
    padding: 12px 16px;
    display: flex;
    flex-direction: column;
    gap: 10px;
  }
  .ctrl-row {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    gap: 8px;
  }
  button {
    background: var(--panel-2);
    color: var(--text);
    border: 1px solid var(--border);
    border-radius: 8px;
    padding: 7px 12px;
    font-size: 13px;
    cursor: pointer;
    font-weight: 600;
  }
  button:hover { border-color: var(--cyan); color: #fff; }
  button.primary { background: #0284c7; border-color: #38bdf8; color: #fff; }
  button.danger { background: #991b1b; border-color: #ef4444; color: #fff; }
  input[type="range"] {
    width: 100%;
    accent-color: #38bdf8;
    cursor: pointer;
  }
  .hint {
    font-size: 11px;
    color: var(--muted);
    margin-left: auto;
  }
</style>
</head>
<body>

<div class="header">
  <div class="title-wrap">
    <h1>RK3568 + STM32 多模态黑匣子事故回放 · Event #<span id="hdrEventId"></span></h1>
    <div class="sub" id="hdrSub"></div>
  </div>
  <div class="badges" id="hdrBadges"></div>
</div>

<div class="grid">
  <!-- Left: Video Frame Player -->
  <div class="card">
    <div class="card-title">
      <span>🎥 OV8858 5fps 预录+后录连拍画面 (640×480 NV12 → JPEG)</span>
      <span id="frameCounter" style="font-family: ui-monospace, monospace; color: var(--cyan);"></span>
    </div>
    <div class="stage">
      <img id="mainImg" alt="OV8858 Event Frame" />
      <div class="hud-top">
        <span id="hudTime" class="hud-pill pre">t = 0 ms</span>
        <span id="hudPhase" class="hud-pill pre">PRE-EVENT</span>
      </div>
    </div>
    <div class="filmstrip" id="filmstrip"></div>
  </div>

  <!-- Right: Synchronized 200Hz IMU Chart -->
  <div class="card">
    <div class="card-title">
      <span>📈 STM32F411 + MPU6050 200Hz 同步姿态波形 (点击/拖动波形联动画面)</span>
      <span id="imuMeta" style="font-family: ui-monospace, monospace; color: var(--amber);"></span>
    </div>
    <div class="chart-wrap">
      <canvas id="imuCanvas"></canvas>
    </div>
    <div class="legend">
      <span><i class="dot" style="background:#38bdf8"></i>Pitch (°)</span>
      <span><i class="dot" style="background:#f59e0b"></i>Roll (°)</span>
      <span><i class="dot" style="background:rgba(239,68,68,0.45)"></i>倾倒告警激活区 (alert bit1=1)</span>
      <span><i class="dot" style="background:#ef4444"></i>±45° 进入阈值</span>
      <span><i class="dot" style="background:#ffffff"></i>T0 触发点 (0ms)</span>
    </div>
    <div class="readouts">
      <div class="metric"><div class="k">相对触发时间 (rel_ms)</div><div class="v" id="mTime">0 ms</div></div>
      <div class="metric"><div class="k">Pitch 俯仰角</div><div class="v" id="mPitch" style="color:var(--cyan)">0.00°</div></div>
      <div class="metric"><div class="k">Roll 横滚角</div><div class="v" id="mRoll" style="color:var(--amber)">0.00°</div></div>
      <div class="metric"><div class="k">STM32 帧序号 (seq)</div><div class="v" id="mSeq">0</div></div>
      <div class="metric"><div class="k">状态机标志 (alert_flags)</div><div class="v" id="mAlert">NORMAL</div></div>
      <div class="metric"><div class="k">加速度原始值 (ax, ay, az)</div><div class="v" id="mAccel" style="font-size:13px">0, 0, 0</div></div>
    </div>
  </div>
</div>

<div class="controls">
  <input type="range" id="scrubber" min="-3600" max="1000" step="5" value="-3448" />
  <div class="ctrl-row">
    <button id="btnPlay" class="primary">▶ 播放 (Space)</button>
    <button id="btnPrev">◀ 上一帧</button>
    <button id="btnNext">下一帧 ▶</button>
    <button id="btnT0" class="danger">⚡ 跳到 T0 触发瞬间</button>
    <button id="btnSpeed">速度: 0.5×</button>
    <span class="hint">快捷键：Space 播放/暂停 · ←/→ 逐帧切换 · 拖动波形图任意位置即时定位</span>
  </div>
</div>

<script>
const DATA = __PAYLOAD_JSON__;

const manifest = DATA.manifest;
const frames = DATA.frames;   // [{index, seq, rel_ms, file, bytes, data_uri}]
const imu = DATA.imu;         // [{seq, rel_ms, pitch, roll, alert, ax, ay, az}]

const minT = Math.min(imu.length ? imu[0].rel_ms : -3600, frames.length ? frames[0].rel_ms : -3600);
const maxT = Math.max(imu.length ? imu[imu.length - 1].rel_ms : 1000, frames.length ? frames[frames.length - 1].rel_ms : 1000);

// Populate header
document.getElementById('hdrEventId').textContent = manifest.event_id;
document.getElementById('hdrSub').textContent =
  `Session #${manifest.session_id} · Reason: ${manifest.reason} · Host Monotonic Anchor T0 = ${manifest.trigger.host_mono_ns} ns`;

const badgesEl = document.getElementById('hdrBadges');
const badgeList = [
  { cls: 'alert', html: `Trigger: <strong>Pitch ${manifest.trigger.pitch_deg.toFixed(2)}° / Roll ${manifest.trigger.roll_deg.toFixed(2)}°</strong>` },
  { cls: '', html: `Video: <strong>${frames.length} frames</strong> (${manifest.video.pre_frames} pre + ${manifest.video.post_frames} post)` },
  { cls: '', html: `IMU: <strong>${imu.length} rows</strong> (200Hz)` },
  { cls: '', html: `DB Flush: <strong>${manifest.imu.db_flush_ms.toFixed(2)} ms</strong>` }
];
badgeList.forEach(b => {
  const d = document.createElement('div');
  d.className = 'badge ' + b.cls;
  d.innerHTML = b.html;
  badgesEl.appendChild(d);
});
document.getElementById('imuMeta').textContent = `${imu.length} samples [${manifest.imu.first_rel_ms}ms .. +${manifest.imu.last_rel_ms}ms]`;

// Build filmstrip
const filmstrip = document.getElementById('filmstrip');
const thumbEls = frames.map((f, i) => {
  const div = document.createElement('div');
  div.className = 'thumb' + (f.rel_ms >= 0 ? ' post-thumb' : '');
  div.innerHTML = `<img src="${f.data_uri}" /><div class="cap">${f.rel_ms >= 0 ? '+' : ''}${f.rel_ms}ms</div>`;
  div.onclick = () => { stopPlay(); setTime(f.rel_ms); };
  filmstrip.appendChild(div);
  return div;
});

const scrubber = document.getElementById('scrubber');
scrubber.min = minT;
scrubber.max = maxT;

let currentT = minT;
let playing = false;
let speed = 0.5;
const speeds = [0.25, 0.5, 1.0];
let speedIdx = 1;
let lastRaf = 0;

function findNearestIndex(arr, t) {
  let lo = 0, hi = arr.length - 1;
  while (lo < hi) {
    const mid = (lo + hi) >> 1;
    if (arr[mid].rel_ms < t) lo = mid + 1;
    else hi = mid;
  }
  if (lo > 0 && Math.abs(arr[lo - 1].rel_ms - t) < Math.abs(arr[lo].rel_ms - t)) {
    return lo - 1;
  }
  return lo;
}

const canvas = document.getElementById('imuCanvas');
const ctx = canvas.getContext('2d');

function drawChart() {
  const dpr = window.devicePixelRatio || 1;
  const rect = canvas.getBoundingClientRect();
  canvas.width = Math.max(300, Math.floor(rect.width * dpr));
  canvas.height = Math.max(200, Math.floor(rect.height * dpr));
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);

  const W = rect.width;
  const H = rect.height;
  const padL = 46, padR = 14, padT = 16, padB = 28;
  const plotW = W - padL - padR;
  const plotH = H - padT - padB;

  ctx.fillStyle = '#020617';
  ctx.fillRect(0, 0, W, H);

  // Determine Y range (at least -70..+70 deg)
  let yMin = -65, yMax = 65;
  for (const r of imu) {
    if (r.pitch < yMin) yMin = Math.floor(r.pitch - 10);
    if (r.pitch > yMax) yMax = Math.ceil(r.pitch + 10);
    if (r.roll < yMin) yMin = Math.floor(r.roll - 10);
    if (r.roll > yMax) yMax = Math.ceil(r.roll + 10);
  }
  const xOf = t => padL + ((t - minT) / (maxT - minT)) * plotW;
  const yOf = v => padT + ((yMax - v) / (yMax - yMin)) * plotH;

  // Grid lines
  ctx.strokeStyle = 'rgba(148, 163, 184, 0.14)';
  ctx.lineWidth = 1;
  ctx.font = '11px ui-monospace, Consolas, monospace';
  ctx.fillStyle = '#64748b';
  for (let deg = -90; deg <= 90; deg += 30) {
    if (deg < yMin || deg > yMax) continue;
    const y = yOf(deg);
    ctx.beginPath(); ctx.moveTo(padL, y); ctx.lineTo(W - padR, y); ctx.stroke();
    ctx.fillText(`${deg}°`, 6, y + 4);
  }
  for (let t = -3500; t <= 1000; t += 500) {
    if (t < minT || t > maxT) continue;
    const x = xOf(t);
    ctx.beginPath(); ctx.moveTo(x, padT); ctx.lineTo(x, H - padB); ctx.stroke();
    ctx.fillText(`${t >= 0 ? '+' : ''}${(t/1000).toFixed(1)}s`, x - 16, H - 8);
  }

  // Shaded tilt-active regions (alert bit1)
  ctx.fillStyle = 'rgba(239, 68, 68, 0.18)';
  let inAlarm = false, aStart = 0;
  for (let i = 0; i < imu.length; i++) {
    const active = (imu[i].alert & 2) !== 0;
    if (active && !inAlarm) { inAlarm = true; aStart = imu[i].rel_ms; }
    if ((!active || i === imu.length - 1) && inAlarm) {
      const aEnd = imu[i].rel_ms;
      const x1 = xOf(aStart), x2 = xOf(aEnd);
      ctx.fillRect(x1, padT, Math.max(2, x2 - x1), plotH);
      inAlarm = false;
    }
  }

  // +/-45 deg threshold dashed lines
  ctx.save();
  ctx.setLineDash([5, 4]);
  ctx.strokeStyle = 'rgba(239, 68, 68, 0.65)';
  [45, -45].forEach(th => {
    if (th >= yMin && th <= yMax) {
      const y = yOf(th);
      ctx.beginPath(); ctx.moveTo(padL, y); ctx.lineTo(W - padR, y); ctx.stroke();
    }
  });
  // T0 trigger vertical line
  const x0 = xOf(0);
  ctx.strokeStyle = 'rgba(255, 255, 255, 0.85)';
  ctx.beginPath(); ctx.moveTo(x0, padT); ctx.lineTo(x0, H - padB); ctx.stroke();
  ctx.fillStyle = '#ffffff';
  ctx.fillText('T0', x0 + 4, padT + 12);
  ctx.restore();

  // Plot Roll (amber) & Pitch (cyan)
  const plotSeries = (key, color) => {
    ctx.strokeStyle = color;
    ctx.lineWidth = 2;
    ctx.beginPath();
    imu.forEach((r, idx) => {
      const x = xOf(r.rel_ms), y = yOf(r[key]);
      if (idx === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
    });
    ctx.stroke();
  };
  plotSeries('roll', '#f59e0b');
  plotSeries('pitch', '#38bdf8');

  // Current playhead cursor
  const xc = xOf(currentT);
  ctx.strokeStyle = '#f43f5e';
  ctx.lineWidth = 2;
  ctx.beginPath(); ctx.moveTo(xc, padT); ctx.lineTo(xc, H - padB); ctx.stroke();

  if (imu.length) {
    const s = imu[findNearestIndex(imu, currentT)];
    ctx.fillStyle = '#38bdf8';
    ctx.beginPath(); ctx.arc(xOf(s.rel_ms), yOf(s.pitch), 4.5, 0, Math.PI * 2); ctx.fill();
    ctx.fillStyle = '#f59e0b';
    ctx.beginPath(); ctx.arc(xOf(s.rel_ms), yOf(s.roll), 4.5, 0, Math.PI * 2); ctx.fill();
  }
}

function setTime(t) {
  currentT = Math.max(minT, Math.min(maxT, Math.round(t)));
  scrubber.value = currentT;

  // Update frame
  if (frames.length) {
    const fi = findNearestIndex(frames, currentT);
    const f = frames[fi];
    document.getElementById('mainImg').src = f.data_uri;
    document.getElementById('frameCounter').textContent = `Frame ${fi + 1} / ${frames.length} (seq ${f.seq})`;
    const hudTime = document.getElementById('hudTime');
    const hudPhase = document.getElementById('hudPhase');
    hudTime.textContent = `t = ${f.rel_ms >= 0 ? '+' : ''}${f.rel_ms} ms`;
    const isPost = f.rel_ms >= 0;
    hudTime.className = 'hud-pill ' + (isPost ? 'post' : 'pre');
    hudPhase.className = 'hud-pill ' + (isPost ? 'post' : 'pre');
    hudPhase.textContent = isPost ? 'POST-EVENT · TILTED' : 'PRE-EVENT BUFFER';

    thumbEls.forEach((el, idx) => el.classList.toggle('active', idx === fi));
    thumbEls[fi].scrollIntoView({ behavior: 'smooth', block: 'nearest', inline: 'center' });
  }

  // Update IMU metrics
  if (imu.length) {
    const s = imu[findNearestIndex(imu, currentT)];
    document.getElementById('mTime').textContent = `${s.rel_ms >= 0 ? '+' : ''}${s.rel_ms} ms`;
    document.getElementById('mPitch').textContent = `${s.pitch.toFixed(2)}°`;
    document.getElementById('mRoll').textContent = `${s.roll.toFixed(2)}°`;
    document.getElementById('mSeq').textContent = s.seq;
    const al = document.getElementById('mAlert');
    const tiltOn = (s.alert & 2) !== 0;
    al.textContent = tiltOn ? `TILT ACTIVE (0x${s.alert.toString(16).toUpperCase()})` : `NORMAL (0x${s.alert.toString(16).toUpperCase()})`;
    al.style.color = tiltOn ? '#ef4444' : '#22c55e';
    document.getElementById('mAccel').textContent = `${s.ax}, ${s.ay}, ${s.az}`;
  }

  drawChart();
}

function tick(ts) {
  if (!playing) return;
  if (lastRaf === 0) lastRaf = ts;
  const dt = (ts - lastRaf) * speed;
  lastRaf = ts;
  let nextT = currentT + dt;
  if (nextT > maxT) nextT = minT;
  setTime(nextT);
  requestAnimationFrame(tick);
}

function startPlay() {
  if (playing) return;
  playing = true;
  lastRaf = 0;
  document.getElementById('btnPlay').textContent = '⏸ 暂停 (Space)';
  requestAnimationFrame(tick);
}

function stopPlay() {
  playing = false;
  document.getElementById('btnPlay').textContent = '▶ 播放 (Space)';
}

document.getElementById('btnPlay').onclick = () => playing ? stopPlay() : startPlay();
document.getElementById('btnPrev').onclick = () => {
  stopPlay();
  const fi = findNearestIndex(frames, currentT);
  if (fi > 0) setTime(frames[fi - 1].rel_ms);
};
document.getElementById('btnNext').onclick = () => {
  stopPlay();
  const fi = findNearestIndex(frames, currentT);
  if (fi + 1 < frames.length) setTime(frames[fi + 1].rel_ms);
};
document.getElementById('btnT0').onclick = () => { stopPlay(); setTime(0); };
document.getElementById('btnSpeed').onclick = () => {
  speedIdx = (speedIdx + 1) % speeds.length;
  speed = speeds[speedIdx];
  document.getElementById('btnSpeed').textContent = `速度: ${speed}×`;
};
scrubber.oninput = e => { stopPlay(); setTime(Number(e.target.value)); };

// Click/drag directly on canvas waveform
let dragging = false;
function scrubFromCanvas(e) {
  const rect = canvas.getBoundingClientRect();
  const padL = 46, padR = 14;
  const ratio = Math.max(0, Math.min(1, (e.clientX - rect.left - padL) / (rect.width - padL - padR)));
  setTime(minT + ratio * (maxT - minT));
}
canvas.addEventListener('mousedown', e => { dragging = true; stopPlay(); scrubFromCanvas(e); });
window.addEventListener('mousemove', e => { if (dragging) scrubFromCanvas(e); });
window.addEventListener('mouseup', () => { dragging = false; });

window.addEventListener('keydown', e => {
  if (e.code === 'Space') { e.preventDefault(); playing ? stopPlay() : startPlay(); }
  else if (e.code === 'ArrowLeft') { document.getElementById('btnPrev').click(); }
  else if (e.code === 'ArrowRight') { document.getElementById('btnNext').click(); }
});
window.addEventListener('resize', drawChart);

// Initialize right at T0 or earliest frame
setTime(minT);
</script>
</body>
</html>
"""


def build_replay(event_dir: Path, out_html: Path) -> None:
    manifest_path = event_dir / "manifest.json"
    imu_csv_path = event_dir / "imu_window.csv"
    if not manifest_path.exists() or not imu_csv_path.exists():
        raise FileNotFoundError(f"Missing manifest.json or imu_window.csv in {event_dir}")

    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))

    # Load and base64-encode all JPEGs so HTML works 100% offline anywhere
    frames_payload = []
    for f in manifest.get("video", {}).get("frames", []):
        jpg_path = event_dir / f["file"]
        if not jpg_path.exists():
            continue
        b64 = base64.b64encode(jpg_path.read_bytes()).decode("ascii")
        frames_payload.append({
            "index": f["index"],
            "seq": f["seq"],
            "rel_ms": f["rel_ms"],
            "file": f["file"],
            "bytes": f["bytes"],
            "data_uri": f"data:image/jpeg;base64,{b64}",
        })

    # Load 200Hz IMU CSV
    imu_payload = []
    with imu_csv_path.open("r", encoding="utf-8", newline="") as fp:
        reader = csv.DictReader(fp)
        for row in reader:
            imu_payload.append({
                "seq": int(row["seq"]),
                "rel_ms": int(row["rel_ms"]),
                "pitch": float(row["pitch_deg"]),
                "roll": float(row["roll_deg"]),
                "alert": int(row["alert_flags"]),
                "ax": int(row["ax"]),
                "ay": int(row["ay"]),
                "az": int(row["az"]),
            })

    payload = {
        "manifest": manifest,
        "frames": frames_payload,
        "imu": imu_payload,
    }

    html = HTML_TEMPLATE.replace("__EVENT_ID__", str(manifest.get("event_id", 0)))
    html = html.replace("__PAYLOAD_JSON__", json.dumps(payload, separators=(",", ":")))

    out_html.parent.mkdir(parents=True, exist_ok=True)
    out_html.write_text(html, encoding="utf-8")
    print(f"[replay] Generated {out_html} ({out_html.stat().st_size:,} bytes, "
          f"{len(frames_payload)} frames, {len(imu_payload)} IMU rows)")


def main() -> int:
    if len(sys.argv) < 2:
        print("Usage: build_replay_html.py <event_dir> [output_html]")
        return 1
    ev_dir = Path(sys.argv[1])
    out_html = Path(sys.argv[2]) if len(sys.argv) >= 3 else (ev_dir / "replay.html")
    build_replay(ev_dir, out_html)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
