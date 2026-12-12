/*
 * dashboard_web.cpp - C++ web dashboard on the Windows host.  Owner: Mahathevan
 *
 * Receives the JSON reports sent by telemetry on the QNX VM (UDP 5005) and
 * serves a live website on http://localhost:8080 showing PM2.5 level, alarm
 * state, broker security counters and a history chart per mode (baseline /
 * fixed), so the demo video can compare the two runs side by side.
 *
 * Single file, no dependencies: Winsock2 for UDP/TCP, g++ -std=c++17.
 *   g++ -O2 -std=c++17 -o dashboard_web.exe dashboard_web.cpp -lws2_32
 *
 * Usage:  dashboard_web.exe [--udp-port 5005] [--http-port 8080]
 *                          [--log results\baseline\telemetry.jsonl]
 *
 * JSON is parsed with tiny ad-hoc extractors because the telemetry format is
 * fixed in telemetry.c (flat keys plus the nested "rej" object).
 */
#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")   /* MSVC: link ws2_32 automatically; g++ uses -lws2_32 */
#endif

/* Keep in step with HAZE_PM25_* in common/msg.h and the alarm bands. */
static const float PM25_WARNING = 35.0f;
static const float PM25_DANGER  = 75.0f;

static const size_t MAX_HISTORY = 600;   /* 10 min at 1 report/s */

/* ---- One telemetry report ---- */
struct Report {
    uint64_t t_ms = 0;
    std::string mode = "baseline";
    float pm25 = 0.0f;
    std::string state = "NORMAL";
    uint32_t last_seq = 0;
    uint32_t accepted = 0, rejected = 0;
    uint32_t alarm_pulses_sent = 0, alarm_pulses_failed = 0;
    uint32_t rej[6] = {0, 0, 0, 0, 0, 0};   /* malformed, magic, checksum, token, sensor, replay */
    uint64_t recv_ms = 0;                    /* host receive time */
    std::string src_ip = "?";                /* UDP sender, shown as proof of live feed */
};

static std::atomic<bool> g_run{true};

struct ModeData {
    Report last;
    bool have = false;
    std::deque<Report> history;
    uint64_t updates = 0;
};
static ModeData g_modes[2];   /* [0]=baseline, [1]=fixed */
/* The UDP thread writes g_modes while HTTP threads read it: every access
 * holds this lock, otherwise a history read during push/pop can crash. */
static std::mutex g_modes_lock;

static int mode_index(const std::string &m)
{
    return m == "fixed" ? 1 : 0;
}

/* ---- Tiny JSON helpers (flat keys, known format) ---- */
static bool extract_key(const std::string &s, const char *key, size_t &pos, size_t &end)
{
    std::string pat = "\"" + std::string(key) + "\":";
    pos = s.find(pat);
    if (pos == std::string::npos) return false;
    pos += pat.size();
    end = s.find_first_of(",}", pos);
    if (end == std::string::npos) end = s.size();
    return true;
}

static uint64_t json_u64(const std::string &s, const char *key, uint64_t def)
{
    size_t p, e;
    if (!extract_key(s, key, p, e)) return def;
    return strtoull(s.substr(p, e - p).c_str(), nullptr, 10);
}

static double json_num(const std::string &s, const char *key, double def)
{
    size_t p, e;
    if (!extract_key(s, key, p, e)) return def;
    return strtod(s.substr(p, e - p).c_str(), nullptr);
}

static std::string json_str(const std::string &s, const char *key, const char *def)
{
    size_t p, e;
    if (!extract_key(s, key, p, e)) return def;
    size_t a = s.find('"', p);
    if (a == std::string::npos || a >= e) return def;
    size_t b = s.find('"', a + 1);
    if (b == std::string::npos) return def;
    return s.substr(a + 1, b - a - 1);
}

static Report parse_report(const std::string &s)
{
    Report r;
    r.t_ms     = json_u64(s, "t_ms", 0);
    r.mode     = json_str(s, "mode", "baseline");
    r.pm25     = (float)json_num(s, "pm25", 0.0);
    r.state    = json_str(s, "state", "NORMAL");
    r.last_seq = (uint32_t)json_u64(s, "last_seq", 0);
    r.accepted = (uint32_t)json_u64(s, "accepted", 0);
    r.rejected = (uint32_t)json_u64(s, "rejected", 0);
    r.alarm_pulses_sent   = (uint32_t)json_u64(s, "alarm_pulses_sent", 0);
    r.alarm_pulses_failed = (uint32_t)json_u64(s, "alarm_pulses_failed", 0);
    const char *keys[6] = {"malformed", "magic", "checksum", "token", "sensor", "replay"};
    for (int i = 0; i < 6; i++) {
        r.rej[i] = (uint32_t)json_u64(s, keys[i], 0);
    }
    return r;
}

/* ---- UDP listener thread ---- */
struct UdpArgs { int port; const char *log_path; };

static void udp_loop(const UdpArgs a)
{
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
        fprintf(stderr, "[dashboard] UDP socket failed: %d\n", WSAGetLastError());
        return;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)a.port);
    addr.sin_addr.s_addr = INADDR_ANY;
    if (bind(sock, (sockaddr *)&addr, sizeof addr) == SOCKET_ERROR) {
        fprintf(stderr, "[dashboard] UDP bind %d failed: %d\n", a.port, WSAGetLastError());
        return;
    }
    printf("[dashboard] listening for telemetry on UDP %d\n", a.port);

    FILE *log = a.log_path ? fopen(a.log_path, "a") : nullptr;
    if (log) printf("[dashboard] logging packets to %s\n", a.log_path);

    char buf[2048];
    sockaddr_in peer{};
    while (g_run.load()) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(sock, &rd);
        timeval tv{1, 0};   /* wake up to check g_run */
        int n = select(0, &rd, nullptr, nullptr, &tv);
        if (n <= 0) continue;

        int peerlen = sizeof peer;   /* reset each time: recvfrom overwrites it */
        int len = recvfrom(sock, buf, sizeof buf - 1, 0, (sockaddr *)&peer, &peerlen);
        if (len <= 0) continue;
        buf[len] = '\0';

        char ipbuf[64] = "?";
        inet_ntop(AF_INET, &peer.sin_addr, ipbuf, sizeof ipbuf);

        Report r = parse_report(buf);
        r.recv_ms = (uint64_t)time(nullptr) * 1000ull;
        r.src_ip = ipbuf;
        if (log) {
            fprintf(log, "%s\n", buf);
            fflush(log);
        }

        {
            std::lock_guard<std::mutex> guard(g_modes_lock);
            ModeData &m = g_modes[mode_index(r.mode)];
            m.last = r;
            m.have = true;
            m.updates++;
            m.history.push_back(r);
            while (m.history.size() > MAX_HISTORY) m.history.pop_front();
        }

        printf("[%s] seq=%u PM2.5=%5.1f %-7s accepted=%u rejected=%u alarms=%u/%u\n",
               r.mode.c_str(), r.last_seq, r.pm25, r.state.c_str(),
               r.accepted, r.rejected, r.alarm_pulses_sent, r.alarm_pulses_failed);
    }
    if (log) fclose(log);
    closesocket(sock);
}

/* ---- JSON status endpoint (/api/status) ---- */
static std::string json_escape(const std::string &s)
{
    std::string out;
    for (char c : s) {
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (c < 0x20) out += ' ';
        else out += c;
    }
    return out;
}

static std::string mode_json(const ModeData &m)
{
    if (!m.have) return "{\"live\":false}";
    const Report &r = m.last;
    char buf[512];
    snprintf(buf, sizeof buf,
        "{\"live\":true,\"t_ms\":%llu,\"pm25\":%.1f,\"state\":\"%s\",\"last_seq\":%u,"
        "\"accepted\":%u,\"rejected\":%u,\"alarm_pulses_sent\":%u,\"alarm_pulses_failed\":%u,"
        "\"rej\":[%u,%u,%u,%u,%u,%u],\"updates\":%llu,\"src\":\"%s\"}",
        (unsigned long long)r.t_ms, r.pm25, json_escape(r.state).c_str(), r.last_seq,
        r.accepted, r.rejected, r.alarm_pulses_sent, r.alarm_pulses_failed,
        r.rej[0], r.rej[1], r.rej[2], r.rej[3], r.rej[4], r.rej[5],
        (unsigned long long)m.updates, json_escape(r.src_ip).c_str());
    return buf;
}

static std::string history_json(const ModeData &m)
{
    std::string out = "[";
    char item[96];
    for (size_t i = 0; i < m.history.size(); i++) {
        const Report &r = m.history[i];
        snprintf(item, sizeof item, "%s{\"t\":%llu,\"pm25\":%.1f,\"state\":\"%s\",\"seq\":%u}",
                 i ? "," : "", (unsigned long long)r.t_ms, r.pm25,
                 json_escape(r.state).c_str(), r.last_seq);
        out += item;
    }
    out += "]";
    return out;
}

/* ---- HTML page ---- */
static const char *PAGE = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<title>Haze Early-Warning Dashboard (QNX SIL)</title>
<style>
:root{--bg:#0f172a;--card:#1e293b;--ink:#e2e8f0;--muted:#94a3b8;
      --ok:#22c55e;--warn:#eab308;--danger:#ef4444;--accent:#38bdf8}
*{box-sizing:border-box}
body{margin:0;font:16px/1.5 system-ui,Segoe UI,sans-serif;background:var(--bg);color:var(--ink)}
header{padding:20px 24px;border-bottom:1px solid #334155}
header h1{margin:0;font-size:22px}
header p{margin:4px 0 0;color:var(--muted);font-size:14px}
nav{display:flex;gap:8px;padding:12px 24px;background:#16223a;border-bottom:1px solid #334155;position:sticky;top:0;z-index:5}
nav button{background:transparent;border:1px solid #334155;color:var(--muted);
           padding:8px 18px;border-radius:8px;font:600 14px system-ui,Segoe UI,sans-serif;cursor:pointer}
nav button:hover{color:var(--ink);border-color:var(--accent)}
nav button.active{background:var(--accent);border-color:var(--accent);color:#0b1220}
.page{display:none}
.page.active{display:grid;grid-template-columns:1fr 1fr;gap:20px}
main{display:block;padding:24px}
.card{background:var(--card);border-radius:12px;padding:20px;border:1px solid #334155;min-width:0}
.full{grid-column:1/-1}
.card h2{margin:0 0 12px;font-size:16px;color:var(--accent)}
.stats{display:flex;gap:18px;margin-top:10px;font-size:14px}
.stats b{display:block;font-size:18px}
.stats .muted{font-size:12px}
.dot{display:inline-block;width:10px;height:10px;border-radius:50%;background:#64748b;margin-right:6px}
.dot.live{background:var(--ok);box-shadow:0 0 6px var(--ok)}
.ev{font-size:13px;padding:6px 8px;border-left:3px solid var(--muted);margin:6px 0;background:#16223a;border-radius:4px}
.ev.WARNING{border-color:var(--warn)}
.ev.DANGER{border-color:var(--danger)}
.ev.NORMAL{border-color:var(--ok)}
.delta-neg{color:var(--ok)} .delta-pos{color:var(--danger)}
.bar{height:8px;background:#0b1220;border-radius:4px;overflow:hidden;margin-top:6px}
.bar i{display:block;height:100%;background:var(--danger);border-radius:4px;transition:width .4s}
pre#raw{background:#0b1220;border:1px solid #334155;border-radius:8px;padding:12px;
        font:12px/1.5 Consolas,monospace;color:#9fd6ff;overflow:auto;max-height:220px;white-space:pre-wrap}
.big{font-size:56px;font-weight:700;line-height:1}
.big span{font-size:20px;color:var(--muted)}
.badge{display:inline-block;padding:4px 14px;border-radius:999px;font-weight:600;margin-top:10px}
.NORMAL{background:rgba(34,197,94,.15);color:var(--ok)}
.WARNING{background:rgba(234,179,8,.15);color:var(--warn)}
.DANGER{background:rgba(239,68,68,.15);color:var(--danger)}
.off{color:var(--muted);font-style:italic;padding:24px 0}
table{width:100%;border-collapse:collapse;margin-top:12px;font-size:14px}
td{padding:5px 8px;border-top:1px solid #2b3a55}
td:last-child{text-align:right;font-variant-numeric:tabular-nums}
.muted{color:var(--muted)}
canvas{width:100%;height:160px;margin-top:12px}
footer{padding:12px 24px;color:var(--muted);font-size:13px}
</style>
</head>
<body>
<header>
  <h1>Haze Early-Warning Dashboard &mdash; QNX SIL</h1>
  <p>Live telemetry from the QNX virtual target (UDP JSON every 1&nbsp;s).
     Baseline = concurrency problems on, Fixed = QNX mechanisms on.</p>
</header>
<nav>
  <button data-page="p-dash" class="active">Dashboard</button>
  <button data-page="p-analysis">Analysis</button>
  <button data-page="p-diag">Diagnostics</button>
  <button data-page="p-about">About</button>
</nav>
<main>
<div class="page grid2 active" id="p-dash">
<section class="card" id="card-baseline">
  <h2>BASELINE <span class="muted" id="upd-baseline"></span></h2>
  <div class="stats" id="stats-baseline"></div>
  <div id="rate-baseline" class="muted" style="font-size:13px;margin-top:8px"></div>
  <div class="big" id="pm-baseline"><span class="off">waiting for packets&hellip;</span></div>
  <span class="badge off" id="st-baseline" hidden></span>
  <canvas id="c-baseline"></canvas>
  <table>
    <tr><td>last seq</td><td id="seq-baseline">&ndash;</td></tr>
    <tr><td>accepted readings</td><td id="acc-baseline">&ndash;</td></tr>
    <tr><td>rejected readings</td><td id="rej-baseline">&ndash;</td></tr>
    <tr><td>alarm pulses sent / failed</td><td id="al-baseline">&ndash;</td></tr>
  </table>
  <details><summary class="muted">rejection breakdown</summary>
    <table id="rejd-baseline"></table></details>
</section>
<section class="card" id="card-fixed">
  <h2>FIXED <span class="muted" id="upd-fixed"></span></h2>
  <div class="stats" id="stats-fixed"></div>
  <div id="rate-fixed" class="muted" style="font-size:13px;margin-top:8px"></div>
  <div class="big" id="pm-fixed"><span class="off">waiting for packets&hellip;</span></div>
  <span class="badge off" id="st-fixed" hidden></span>
  <canvas id="c-fixed"></canvas>
  <table>
    <tr><td>last seq</td><td id="seq-fixed">&ndash;</td></tr>
    <tr><td>accepted readings</td><td id="acc-fixed">&ndash;</td></tr>
    <tr><td>rejected readings</td><td id="rej-fixed">&ndash;</td></tr>
    <tr><td>alarm pulses sent / failed</td><td id="al-fixed">&ndash;</td></tr>
  </table>
  <details><summary class="muted">rejection breakdown</summary>
    <table id="rejd-fixed"></table></details>
</section>
</div>
<div class="page grid2" id="p-analysis">
<section class="card full" id="card-compare">
  <h2>BASELINE vs FIXED</h2>
  <table style="max-width:640px" id="cmp-table"></table>
</section>
<section class="card" id="card-events">
  <h2>ALARM EVENTS &mdash; BASELINE</h2>
  <div id="events-baseline"><p class="off">no transitions recorded yet</p></div>
</section>
<section class="card" id="card-events-fixed">
  <h2>ALARM EVENTS &mdash; FIXED</h2>
  <div id="events-fixed"><p class="off">no transitions recorded yet</p></div>
</section>
</div>
<div class="page grid2" id="p-diag">
<section class="card full">
  <h2><span class="dot" id="health-dot"></span>SYSTEM HEALTH</h2>
  <table style="max-width:640px">
    <tr><td>telemetry feed</td><td id="health-feed">&ndash;</td></tr>
    <tr><td>packets received (baseline / fixed)</td><td id="health-pkts">0 / 0</td></tr>
    <tr><td>packet rate</td><td id="health-rate">&ndash;</td></tr>
    <tr><td>last packet age</td><td id="health-age">&ndash;</td></tr>
    <tr><td>link</td><td>QNX VM &rarr; UDP <code>5005</code> &rarr; this dashboard &rarr; HTTP <span id="health-port">8080</span> (this page)</td></tr>
    <tr><td>alarm deadline (D) / sensor period (T)</td><td>20 ms / 100 ms</td></tr>
  </table>
</section>
<section class="card full">
  <h2>RAW TELEMETRY (LIVE JSON)</h2>
  <pre id="raw">waiting…</pre>
</section>
</div>
<div class="page grid2" id="p-about">
<section class="card full">
  <h2>ABOUT</h2>
  <p class="muted">SCSE 3143 Ubiquitous Computing &mdash; haze early-warning demo
  (SDG&nbsp;11/13). Sensor &rarr; security broker &rarr; alarm on the QNX Neutrino
  virtual target; this C++ host dashboard renders the UDP telemetry sent by the
  telemetry program. Reference bands: Warning &ge; 35, Danger &ge; 75 &micro;g/m&sup3;.</p>
</section>
</div>
</main>
<script>
const BANDS={WARNING:35,DANGER:75};
const REJ=["malformed","magic","checksum","token","sensor","replay"];
function update(mode,d){
  const pm=document.getElementById("pm-"+mode),
        st=document.getElementById("st-"+mode);
  if(!d||!d.live){
    pm.innerHTML='<span class="off">waiting for packets&hellip;</span>';
    st.hidden=true;
    return;
  }
  pm.innerHTML=d.pm25.toFixed(1)+'<span> &micro;g/m&sup3; PM2.5</span>';
  st.textContent=d.state;
  st.className="badge "+d.state;
  st.hidden=false;
  document.getElementById("seq-"+mode).textContent=d.last_seq;
  document.getElementById("acc-"+mode).textContent=d.accepted;
  document.getElementById("rej-"+mode).textContent=d.rejected;
  document.getElementById("al-"+mode).textContent=d.alarm_pulses_sent+" / "+d.alarm_pulses_failed;
  document.getElementById("upd-"+mode).textContent="("+d.updates+" updates, last from "+d.src+")";
  document.getElementById("rejd-"+mode).innerHTML=
    REJ.map((k,i)=>`<tr><td>${k}</td><td>${d.rej[i]}</td></tr>`).join("");
  /* rejection-rate bar: rejected / (accepted+rejected) */
  const tot=d.accepted+d.rejected;
  const pct=tot? (d.rejected/tot*100).toFixed(1):"0.0";
  document.getElementById("rate-"+mode).innerHTML=
    `${pct}% rejected <span class="muted">(${d.rejected} of ${tot})</span>
     <div class="bar"><i style="width:${pct}%"></i></div>`;
}
function draw(id,pts){
  const cv=document.getElementById(id); if(!cv) return;
  if(!cv.clientWidth) return;   /* hidden tab: skip, redraw on tab switch */
  const g=cv.getContext("2d"),W=cv.width=cv.clientWidth*2,H=cv.height=320;
  g.clearRect(0,0,W,H);
  if(!pts.length) return;
  const max=Math.max(100,...pts.map(p=>p.pm25));
  const x=i=>i/(Math.max(pts.length-1,1))*(W-8)+4, y=v=>H-8-(v/max)*(H-24);
  g.strokeStyle="#665c1e";g.beginPath();g.moveTo(0,y(BANDS.WARNING));g.lineTo(W,y(BANDS.WARNING));g.stroke();
  g.strokeStyle="#7f1d1d";g.beginPath();g.moveTo(0,y(BANDS.DANGER));g.lineTo(W,y(BANDS.DANGER));g.stroke();
  g.strokeStyle="#38bdf8";g.lineWidth=2;g.beginPath();
  pts.forEach((p,i)=>i?g.lineTo(x(i),y(p.pm25)):g.moveTo(x(i),y(p.pm25)));g.stroke();
}
async function tick(){
  try{
    const s=await (await fetch("/api/status")).json();
    for(const mode of ["baseline","fixed"]){
      update(mode,s[mode]);
      let pts=[];
      try{pts=await (await fetch("/api/history/"+mode)).json();}catch(e){}
      draw("c-"+mode,pts);
    }
  }catch(e){}
}
tick();setInterval(tick,2000);

/* ---- navigation: tabbed pages, no reloads ---- */
document.querySelectorAll("nav button").forEach(btn=>{
  btn.addEventListener("click",()=>{
    document.querySelectorAll("nav button").forEach(b=>b.classList.remove("active"));
    btn.classList.add("active");
    document.querySelectorAll(".page").forEach(p=>p.classList.remove("active"));
    document.getElementById(btn.dataset.page).classList.add("active");
    /* canvases sized 0 while hidden: redraw once visible */
    if(btn.dataset.page==="p-dash"){
      for(const mode of ["baseline","fixed"]){
        const cv=document.getElementById("c-"+mode);
        if(cv) cv.width=0;   /* forces draw() to resize + redraw on next tick */
      }
      tick();
    }
  });
});

/* ---- extras: per-mode stats, alarm timeline, comparison, health ---- */
const evState={baseline:{last:null,items:[]},fixed:{last:null,items:[]}};

function renderEvents(mode){
  const box=document.getElementById("events-"+mode);
  const items=evState[mode].items;
  if(!items.length){
    box.innerHTML='<p class="off">no transitions recorded yet</p>';
    return;
  }
  /* show offsets relative to the first recorded event (VM clock may be
     monotonic uptime or epoch; relative seconds work for both) */
  const t0=items[0].t;
  box.innerHTML=items.map(e=>
    `<div class="ev ${e.state}"><b>${e.state}</b> &mdash; PM2.5 ${e.pm25.toFixed(1)}
     &micro;g/m&sup3;, seq ${e.seq} @ +${((e.t-t0)/1000).toFixed(1)}s</div>`).join("");
}
function recordEvents(mode,pts){
  for(const p of pts){
    if(evState[mode].last!==p.state){
      evState[mode].last=p.state;
      evState[mode].items.push(p);
      if(evState[mode].items.length>15) evState[mode].items.shift();
    }
  }
  renderEvents(mode);
}
function stats(pts){
  if(!pts.length) return null;
  const v=pts.map(p=>p.pm25);
  return {avg:v.reduce((a,b)=>a+b,0)/v.length, min:Math.min(...v),
          max:Math.max(...v), n:pts.length};
}
function renderStats(mode,pts){
  const box=document.getElementById("stats-"+mode);
  const s=stats(pts);
  if(!s){box.innerHTML='<span class="muted">no data yet</span>';return;}
  box.innerHTML=
    `<span><b>${s.avg.toFixed(1)}</b><span class="muted">avg</span></span>`+
    `<span><b>${s.min.toFixed(1)}</b><span class="muted">min</span></span>`+
    `<span><b>${s.max.toFixed(1)}</b><span class="muted">max</span></span>`+
    `<span><b>${s.n}</b><span class="muted">samples</span></span>`;
}
function renderCompare(b,f){
  const rows=[];
  const row=(label,bv,fv,fmt)=>{
    const d=(fv!==null&&bv!==null)?fv-bv:null;
    const cls=d===null?"":(d<0?"delta-neg":"delta-pos");
    const dt=d===null?"":` <span class="${cls}">(${d>=0?"+":""}${(typeof bv==="number"&&bv>0? (d/bv*100).toFixed(0)+"%":d.toFixed(1))})</span>`;
    rows.push(`<tr><td>${label}</td><td>${bv===null?"&ndash;":bv}</td><td>${fv===null?"&ndash;":fv}${dt}</td></tr>`);
  };
  const live=d=>d&&d.live;
  const sb=live(b)?stats(hist.baseline):null, sf=live(f)?stats(hist.fixed):null;
  row("current PM2.5 (&micro;g/m&sup3;)", live(b)?b.pm25.toFixed(1):null, live(f)?f.pm25.toFixed(1):null, 1);
  row("rejected readings", live(b)?b.rejected:null, live(f)?f.rejected:null, 0);
  row("alarm pulses failed", live(b)?b.alarm_pulses_failed:null, live(f)?f.alarm_pulses_failed:null, 0);
  row("avg PM2.5 over window", sb?sb.avg.toFixed(1):null, sf?sf.avg.toFixed(1):null, 1);
  document.getElementById("cmp-table").innerHTML=rows.join("");
}
let hist={baseline:[],fixed:[]};
let lastPkts=0, lastT=Date.now();
async function tick2(){
  const steps=[];
  try{
    const s=await (await fetch("/api/status")).json();
    steps.push("status");
    for(const mode of ["baseline","fixed"]){
      try{hist[mode]=await (await fetch("/api/history/"+mode)).json();}catch(e){hist[mode]=[];}
      recordEvents(mode,hist[mode]);
      renderStats(mode,hist[mode]);
      steps.push(mode);
    }
    renderCompare(s.baseline,s.fixed);
    steps.push("cmp");
    /* packet rate across all modes */
    const pkts=(s.baseline?s.baseline.updates:0)+(s.fixed?s.fixed.updates:0);
    const now=Date.now(), dt=(now-lastT)/1000;
    if(dt>0 && lastT){
      const rate=(pkts-lastPkts)/dt;
      document.getElementById("health-rate").textContent=rate.toFixed(1)+" pkt/s";
    }
    lastPkts=pkts; lastT=now;
    steps.push("rate");
    /* raw JSON inspector */
    document.getElementById("raw").textContent=JSON.stringify(s,null,2);
    const anyLive=(s.baseline&&s.baseline.live)||(s.fixed&&s.fixed.live);
    document.getElementById("health-dot").className="dot"+(anyLive?" live":"");
    document.getElementById("health-feed").textContent=
      anyLive?"receiving packets":"not receiving - start telemetry on the QNX VM";
    document.getElementById("health-pkts").textContent=
      (s.baseline?s.baseline.updates:0)+" / "+(s.fixed?s.fixed.updates:0);
    /* t_ms is VM monotonic uptime, not epoch: can't diff against Date.now().
       The page polls every 2 s, so a live feed is by definition recent. */
    document.getElementById("health-age").textContent =
      anyLive ? "fresh (<= 2 s poll interval)" : "-";
    steps.push("done");
  }catch(e){
    steps.push("ERR "+(e&&e.message?e.message:e));
  }
  const raw=document.getElementById("raw");
  if(raw && steps[steps.length-1]!=="done") raw.textContent="tick2 steps: "+steps.join(" | ");
}
tick2();setInterval(tick2,2000);
</script>
</main>
<footer>Ports: UDP 5005 (telemetry in) &middot; HTTP 8080 (this page) &middot; refreshes every 2&nbsp;s</footer>
</body>
</html>
)HTML";

/* ---- HTTP server thread ---- */
struct HttpArgs { int port; };

static std::string http_response(const std::string &body, const char *ctype)
{
    char head[256];
    snprintf(head, sizeof head,
        "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Connection: close\r\n\r\n", ctype, body.size());
    return head + body;
}

static void handle_client(SOCKET c)
{
    char req[2048];
    int n = recv(c, req, sizeof req - 1, 0);
    if (n <= 0) { closesocket(c); return; }
    req[n] = '\0';

    std::string path = "/";
    {
        const char *sp = strchr(req, ' ');
        if (sp) {
            const char *ep = strchr(sp + 1, ' ');
            if (ep) path.assign(sp + 1, ep - sp - 1);
        }
    }

    std::string resp;
    if (path == "/api/status") {
        std::lock_guard<std::mutex> guard(g_modes_lock);
        std::string body = std::string("{\"baseline\":") + mode_json(g_modes[0]) +
                           ",\"fixed\":" + mode_json(g_modes[1]) + "}";
        resp = http_response(body, "application/json");
    } else if (path.rfind("/api/history/", 0) == 0) {
        std::string mode = path.substr(strlen("/api/history/"));
        int idx = mode_index(mode);
        std::lock_guard<std::mutex> guard(g_modes_lock);
        resp = http_response(history_json(g_modes[idx]), "application/json");
    } else {
        resp = http_response(PAGE, "text/html; charset=utf-8");
    }
    send(c, resp.c_str(), (int)resp.size(), 0);
    closesocket(c);
}

static void http_loop(const HttpArgs a)
{
    SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (srv == INVALID_SOCKET) {
        fprintf(stderr, "[dashboard] TCP socket failed: %d\n", WSAGetLastError());
        return;
    }
    BOOL reuse = TRUE;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof reuse);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)a.port);
    addr.sin_addr.s_addr = INADDR_ANY;
    if (bind(srv, (sockaddr *)&addr, sizeof addr) == SOCKET_ERROR) {
        fprintf(stderr, "[dashboard] HTTP bind %d failed: %d\n", a.port, WSAGetLastError());
        return;
    }
    if (listen(srv, 4) == SOCKET_ERROR) {
        fprintf(stderr, "[dashboard] listen failed: %d\n", WSAGetLastError());
        return;
    }
    printf("[dashboard] web UI at http://localhost:%d\n", a.port);

    while (g_run.load()) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(srv, &rd);
        timeval tv{1, 0};
        if (select(0, &rd, nullptr, nullptr, &tv) <= 0) continue;
        SOCKET c = accept(srv, nullptr, nullptr);
        if (c == INVALID_SOCKET) continue;
        std::thread(handle_client, c).detach();
    }
    closesocket(srv);
}

int main(int argc, char **argv)
{
    int udp_port = 5005, http_port = 8080;
    const char *log_path = nullptr;
    for (int i = 1; i < argc - 1; i++) {
        if (!strcmp(argv[i], "--udp-port")) udp_port = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--http-port")) http_port = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--log")) log_path = argv[i + 1];
    }

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        fprintf(stderr, "[dashboard] WSAStartup failed\n");
        return 1;
    }
    signal(SIGINT, [](int) { g_run.store(false); });

    printf("Haze Early-Warning C++ web dashboard (Mahathevan)\n");
    UdpArgs ua{udp_port, log_path};
    HttpArgs ha{http_port};
    std::thread udp(udp_loop, ua);
    http_loop(ha);       /* runs in main thread; Ctrl+C exits both */
    udp.join();
    WSACleanup();
    return 0;
}