// Web UI served from flash. WEBUI_HTML: the fleet UI (phase 5: pages Fleet, Mesh, Show, Alarms, Black box, This
// node, Settings; live state over the WebSocket /ws, polling /api/fleet as the fallback). Its source is
// build/fleet_p5/webui_fleet.html, written into this file by build/fleet_p5/gen_webui.py (edit the source, then run
// it). %N% is replaced per request with a CSP nonce. Also: the setup page of an unconfigured node (SETUP_HTML) and
// the plain-HTTP captive-portal page (CAPTIVE_HTML). Jack numbers J1..J24 are shown to the operator; the API uses
// channel index 0..23 (= J - 1).
//
// Mobile first, for outdoor use at night or in the cold with gloves on a phone (desktop and tablet work the same):
// - big touch targets (>= 52 px, tabs 44 px), 17 px base text, no double-tap zoom, no long-press menu;
// - STOP is a full-width bar at the bottom of every page (thumb reach), fires on touch-down, works without login;
// - FIRE is press-and-hold (0.9 s, the button fills) instead of two taps; releasing early cancels;
// - the channel grid is only rebuilt when its content changes and never while a finger is down;
// - a banner shows when the fleet state is older than 3 s; commands and FIRE are then off;
// - alarms: a banner on every page (Mute / View / Ack all), a short beep sequence once per new alarm (off by
//   default unless served over HTTPS by a node), never a loop;
// - "Sun" toggles a high-contrast light theme for daylight; the screen is kept awake (Wake Lock).
#pragma once

// Look shared by the node UI and the setup page (dark default, "sun" light theme, 52 px touch targets).
#define WEBUI_CSS_COMMON R"CSS(:root{--bg:#0d1117;--card:#161b22;--line:#3d444d;--tx:#f0f3f6;--mu:#9da7b3;--ok:#3fb950;--warn:#e3b341;--bad:#ff6a69;--arm:#ff2d55;--info:#58a6ff;--btn:#262c34;--fire:#ff2d55;--firetx:#fff}
body.sun{--bg:#fff;--card:#f3f3f3;--line:#222;--tx:#000;--mu:#333;--ok:#006b1b;--warn:#8a5a00;--bad:#c00000;--arm:#c00030;--info:#0645ad;--btn:#e2e2e2}
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
html{-webkit-text-size-adjust:100%}
body{margin:0;background:var(--bg);color:var(--tx);font:17px/1.35 system-ui,-apple-system,sans-serif}
button,label.ov,.firebtn{touch-action:manipulation;user-select:none;-webkit-user-select:none;-webkit-touch-callout:none}
header{position:sticky;top:0;z-index:5;background:var(--bg);border-bottom:2px solid var(--line);padding:8px 10px;padding-top:calc(8px + env(safe-area-inset-top));display:flex;gap:8px;align-items:center}
header .t{flex:1;min-width:0}header b{font-size:18px}.mu{color:var(--mu);font-size:15px}
.badge{display:inline-block;padding:3px 10px;border-radius:12px;font-weight:800;font-size:16px;vertical-align:middle}
.SAFE{background:#1f3d2a;color:#5ee07a}.ARMED{background:var(--arm);color:#fff}.FAULT{background:#5a1d1d;color:#ffc9c5}.BOOT{background:#1d2d4a;color:#8cc4ff}
button{font:inherit;color:var(--tx);background:var(--btn);border:2px solid var(--line);border-radius:12px;min-height:52px;padding:10px 14px;cursor:pointer}
button:active{filter:brightness(1.4)}button:disabled{opacity:.35}
.sunb{min-height:44px;min-width:56px;padding:6px 10px;font-size:15px}
)CSS"


static const char WEBUI_HTML[] = R"HTML(<!doctype html><html lang=en><head><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1,viewport-fit=cover"><meta name=color-scheme content="dark light">
<title>Fleet</title>
<style nonce="%N%">
)HTML" WEBUI_CSS_COMMON R"HTML(body{padding-bottom:calc(92px + env(safe-area-inset-bottom))}
header{flex-wrap:wrap;padding-bottom:0}
.tabs{display:flex;gap:4px;overflow-x:auto;width:100%;margin:6px -10px 0;padding:0 10px 6px;scrollbar-width:none}.tabs::-webkit-scrollbar{display:none}
.tabs button{min-height:44px;padding:6px 12px;font-size:15px;border-radius:10px;white-space:nowrap;flex:0 0 auto}
.tabs button.on{background:var(--info);border-color:var(--info);color:#fff;font-weight:800}
.tabs .cnt{display:inline-block;min-width:20px;padding:0 5px;margin-left:4px;border-radius:10px;background:var(--bad);color:#fff;font-size:13px;font-weight:800}
.stopbar{position:fixed;left:0;right:0;bottom:0;z-index:31;padding:8px 10px calc(8px + env(safe-area-inset-bottom));background:var(--bg);border-top:2px solid var(--line)}
.stop{display:block;width:100%;min-height:66px;background:#c00000;border:3px solid #ff8080;color:#fff;font-weight:900;font-size:28px;letter-spacing:.12em}
#banner{position:sticky;top:0;z-index:6;display:flex;gap:8px;align-items:center;background:#8a0000;color:#fff;padding:8px 10px;font-weight:800}
#banner .t{flex:1;min-width:0}#banner button{min-height:44px;background:#fff;color:#8a0000;border-color:#fff;font-weight:800}
#banner.warn{background:#7a5200}#banner.warn button{color:#7a5200}
#conn{background:#7a1d00;color:#fff;font-weight:800;text-align:center;padding:8px;font-size:16px}
main{padding:10px;max-width:1200px;margin:auto}.card{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:10px;margin-bottom:10px}
h2{font-size:15px;margin:0 0 8px;color:var(--mu);text-transform:uppercase;letter-spacing:.05em}
.row{display:flex;flex-wrap:wrap;gap:8px;align-items:center}.grow{flex:1;min-width:0}
.kv{display:grid;grid-template-columns:repeat(auto-fill,minmax(150px,1fr));gap:6px 12px}.kv div span{color:var(--mu);font-size:14px;display:block}
.tiles{display:grid;grid-template-columns:repeat(auto-fill,minmax(160px,1fr));gap:8px}
@media(max-width:400px){.tiles{grid-template-columns:1fr 1fr}}
.tile{border:3px solid var(--line);border-radius:12px;padding:8px;min-height:150px;display:flex;flex-direction:column;gap:3px;cursor:pointer;background:var(--card);font-size:14px;text-align:left;color:var(--tx)}
.tile .n{font-size:30px;font-weight:900;line-height:1}.tile .nm{font-weight:700;font-size:15px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.tile.present{border-color:var(--ok)}.tile.missing{border-color:var(--bad);background:#2a1212}.tile.never{border-style:dashed;opacity:.65}.tile.removed{opacity:.4;border-style:dotted}
body.sun .tile.missing{background:#ffe5e5}
.tile.armed{box-shadow:0 0 0 3px var(--arm) inset}
.hls{display:inline-flex;gap:4px;margin-left:auto;align-items:center}.hl{display:inline-block;width:16px;height:16px;border-radius:50%;border:2px solid #555;background:#000}
.idb{display:inline-block;padding:2px 8px;border:1px solid var(--line);border-radius:9px;font-size:13px;font-weight:700;cursor:pointer}
.st{display:inline-block;padding:1px 7px;border-radius:9px;font-weight:800;font-size:13px}
.st.present{background:#1f3d2a;color:#5ee07a}.st.missing{background:#5a1d1d;color:#ffc9c5}.st.never,.st.removed{background:#333;color:#ccc}
.mb{display:inline-block;padding:1px 7px;border-radius:9px;font-weight:900;font-size:13px;background:#c08a00;color:#000}
.bar{height:8px;border-radius:4px;background:#333;overflow:hidden;margin-top:auto}.bar i{display:block;height:100%}
.q-ok{color:var(--ok)}.q-mid{color:var(--warn)}.q-bad{color:var(--bad)}.mu{color:var(--mu);font-size:14px}
.b-ok{background:var(--ok)}.b-mid{background:var(--warn)}.b-bad{background:var(--bad)}
.err{color:var(--bad);font-weight:700}.okc{color:var(--ok);font-weight:700}.hide{display:none!important}
input,textarea,select{font:inherit;font-size:17px;background:var(--bg);color:var(--tx);border:2px solid var(--line);border-radius:10px;padding:10px;min-height:52px}
textarea{width:100%;min-height:140px;font-family:ui-monospace,monospace}
.w70{width:70px}.w90{width:90px}.w150{width:150px}.wfull{width:100%}
table{border-collapse:collapse;width:100%;font-size:14px}td,th{padding:6px 5px;border-bottom:1px solid var(--line);text-align:left;vertical-align:top}th{color:var(--mu);font-weight:600}
.tw{overflow-x:auto}
.al{display:flex;gap:8px;align-items:center;padding:8px;border-radius:10px;margin-bottom:6px;border:2px solid var(--bad)}.al.ack{border-color:var(--line);opacity:.75}.al .t{flex:1;min-width:0}
.al.off{border-color:var(--line);opacity:.55}
svg text{fill:var(--tx);font:15px system-ui,sans-serif}#mesh svg{width:100%;height:auto;display:block;touch-action:manipulation}
.sheet{position:fixed;inset:0;z-index:8;background:rgba(0,0,0,.6);display:flex;align-items:flex-end;justify-content:center}
.sheet>div{background:var(--bg);border:2px solid var(--line);border-radius:16px 16px 0 0;padding:12px;width:100%;max-width:640px;max-height:85vh;overflow:auto;margin-bottom:calc(84px + env(safe-area-inset-bottom))}
@media(min-width:760px){.sheet{align-items:center}.sheet>div{border-radius:16px;margin-bottom:0}}
.acts{display:grid;grid-template-columns:1fr 1fr;gap:8px}@media(min-width:560px){.acts{grid-template-columns:repeat(3,1fr)}}
.armb{background:#6e1a1a;border-color:var(--arm);color:#fff;font-weight:800}body.sun .armb{background:#ffd6dd;color:#900}
.firebtn{position:relative;overflow:hidden;min-height:58px;background:var(--fire);border:2px solid #ff9db0;color:var(--firetx);font-weight:900;font-size:17px}
.firebtn::before{content:"";position:absolute;left:0;top:0;bottom:0;width:0;background:#fff;opacity:.55}
.firebtn.hold::before{width:100%;transition:width .9s linear}.firebtn span{position:relative}
.fire2{display:grid;gap:10px;margin-bottom:10px}.fire2>.card{margin-bottom:0}
.fa{position:sticky;bottom:calc(90px + env(safe-area-inset-bottom));z-index:4;border:2px solid var(--tx);box-shadow:0 -6px 18px rgba(0,0,0,.45)}
@media(min-width:900px){.fire2{grid-template-columns:minmax(0,1fr) 380px;grid-template-areas:"b p" "b a";grid-template-rows:auto 1fr;align-items:start}.bdc{grid-area:b}.pl{grid-area:p}.fa{grid-area:a;top:130px;bottom:auto;box-shadow:none}}
.sl{white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.sm{min-height:44px;padding:6px 12px;font-size:15px}.tst{display:grid;grid-template-columns:repeat(3,1fr);gap:6px}
.board{display:grid;grid-template-columns:minmax(0,1fr) 58px minmax(0,1fr);gap:6px 6px;max-width:560px;margin-left:auto;margin-right:auto}
.jk{position:relative;display:flex;align-items:center;gap:8px;min-height:58px;padding:5px 8px;border:2px solid var(--line);border-radius:10px;background:var(--bg);text-align:left;font-size:13px;line-height:1.15}
.jk.L{flex-direction:row-reverse}.jk.R{text-align:right}
.jk .tx{flex:1;min-width:0;display:flex;flex-direction:column;overflow:hidden}.jk b{font-size:19px;font-weight:900}
.jk .cs{font-weight:800;white-space:nowrap}.jk .lr{color:var(--mu);white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.led{flex:0 0 auto;width:24px;height:24px;border-radius:5px;border:2px solid #555;background:var(--lc,#000);box-shadow:0 0 12px var(--lc,transparent)}
.jk.s-ok{border-color:var(--ok)}.jk.s-open{border-color:var(--warn)}.jk.s-short{border-color:var(--bad)}.jk.s-noplug .tx{opacity:.6}
.jk .cs.ok{color:var(--ok)}.jk .cs.open{color:var(--warn)}.jk .cs.short,.jk .cs.bad{color:var(--bad)}.jk .cs.noplug{color:var(--mu)}.jk .cs.fired{color:var(--tx)}
.jk.sel{outline:4px solid var(--tx);outline-offset:1px}
.jk .ord{position:absolute;top:-9px;min-width:24px;height:24px;border-radius:12px;background:var(--tx);color:var(--bg);font:900 15px/24px system-ui,sans-serif;text-align:center;font-style:normal;padding:0 4px}
.jk.L .ord{left:-6px}.jk.R .ord{right:-6px}.jk:not(.sel) .ord{display:none}
.jk .wf{font-weight:900;color:var(--arm)}
.hd{display:flex;flex-direction:column;align-items:center;justify-content:center;gap:2px;font-size:11px;color:var(--mu)}.hd .hls{margin:0;gap:8px}.hd .hl{width:20px;height:20px;border-radius:4px}
.lgd{display:flex;flex-wrap:wrap;gap:4px 12px;font-size:13px;color:var(--mu)}.lgd span{display:inline-flex;align-items:center;gap:5px}
.lc{display:inline-block;width:14px;height:14px;border-radius:3px;border:1px solid #555}.lc.g{background:#00ff00}.lc.o{background:#ff8000}.lc.r{background:#ff0000}.lc.w{background:#808080}.lc.c{background:#00ffff}.lc.b{background:#000040}.lc.x{background:#000}
.seg{display:grid;grid-template-columns:1fr 1fr;gap:6px}.seg button.on{background:var(--info);border-color:var(--info);color:#fff;font-weight:800}
.bigb{display:block;width:100%;min-height:72px;font-size:20px;font-weight:900}
.firebtn.bigb{font-size:21px}.firebtn.hold::before{transition-duration:.9s}
.steps{list-style:none;margin:0;padding:0;display:flex;flex-direction:column;gap:6px}.okl{color:var(--ok);font-weight:700;font-size:15px}
.flow{display:flex;flex-wrap:wrap;align-items:center;gap:4px;font-size:15px;color:var(--mu)}.flow span{padding:3px 8px;border-radius:9px;border:1px solid var(--line)}.flow .d{color:var(--ok);border-color:var(--ok)}.flow .c{color:#fff;background:var(--info);border-color:var(--info);font-weight:800}
.steps li{display:flex;align-items:center;gap:10px;padding:6px 8px;border:2px solid var(--line);border-radius:10px;min-height:52px}
.steps li>i{flex:0 0 30px;height:30px;border-radius:15px;font:900 17px/30px system-ui,sans-serif;text-align:center;font-style:normal;background:var(--btn);color:var(--mu)}
.steps li.ok>i{background:var(--ok);color:#000}.steps li.no{border-color:var(--warn)}.steps li.no>i{background:var(--warn);color:#000}.steps li.now{border-color:var(--arm)}.steps li.now>i{background:var(--arm);color:#fff}
.steps li .t{flex:1;min-width:0}.steps li button{min-height:44px;padding:6px 12px;font-size:15px}
.armst{border:3px solid var(--arm);border-radius:12px;padding:10px;margin-top:8px;font-size:19px;font-weight:900;text-align:center}
.armst.pend{border-color:var(--warn)}.arml{color:var(--arm);font-size:15px;margin-top:2px}.arml b{background:var(--arm);color:#fff;padding:1px 8px;border-radius:8px}.armst .mu{font-weight:400}
.cls{font-weight:800}.c-ok{color:var(--ok)}.c-open{color:var(--warn)}.c-short{color:var(--bad)}.c-noplug{color:var(--mu)}
label.ov{margin-top:auto;display:flex;gap:8px;align-items:center;justify-content:center;min-height:48px;border:2px solid var(--line);border-radius:10px;font-size:15px;color:var(--mu)}
label.ov input{width:24px;height:24px;margin:0;min-height:0}label.ov.on{border-color:var(--info);color:var(--tx)}
.pass{color:var(--ok)}.FAIL{color:var(--bad);font-weight:800}.skip{color:var(--mu)}
details{background:var(--card);border:1px solid var(--line);border-radius:12px;margin-bottom:10px}
summary{min-height:52px;padding:14px 12px;font-weight:700;color:var(--mu);text-transform:uppercase;letter-spacing:.05em;font-size:15px;cursor:pointer}
details>div{padding:0 10px 10px}
.ev{font:13px ui-monospace,monospace;max-height:380px;overflow:auto;white-space:pre-wrap}
.prog{height:14px;border-radius:7px;background:#333;overflow:hidden}.prog i{display:block;height:100%;background:var(--info)}
.dlg{position:fixed;inset:0;z-index:30;background:rgba(0,0,0,.72);display:flex;align-items:center;justify-content:center;padding:16px}
.dlg.hide{display:none}.dbox{background:#1b1f26;color:#fff;border:2px solid #555;border-radius:14px;padding:18px;max-width:440px;width:100%;font-size:17px;line-height:1.4}
.dbox .row{margin-top:16px;justify-content:flex-end;gap:10px}.dbox button{min-height:52px;min-width:110px;font-size:17px}
.dbox #dok{background:#c00;border-color:#c00;color:#fff;font-weight:800}
.toast{position:fixed;left:50%;transform:translateX(-50%);bottom:calc(96px + env(safe-area-inset-bottom));z-index:10;background:#222;color:#fff;border:2px solid #666;border-radius:12px;padding:10px 14px;max-width:90vw;font-size:15px}
.big{font-size:19px;font-weight:800}.mt{margin-top:8px}.lnk{color:var(--info);padding:14px 4px;display:inline-block}
.chip{display:inline-block;border:1px solid var(--line);border-radius:9px;padding:0 6px;font-size:12px;margin:1px}
code{font-size:14px}
</style></head><body>
<header><div class=t><b id=hn>Fleet</b> <span id=hb class="badge BOOT">...</span><div class=mu id=hsub>connecting…</div></div>
<button class=sunb id=sun>Sun</button>
<nav class=tabs id=tabs><button data-t=node class=on>Fire</button><button data-t=fleet>Fleet</button><button data-t=mesh>Mesh</button><button data-t=show>Show</button><button data-t=alarms>Alarms<span id=acnt class="cnt hide">0</span></button><button data-t=log>Black box</button><button data-t=set>Settings</button></nav></header>
<div id=banner class=hide><div class=t id=bt></div><button id=bmute>Mute</button><button id=bview>View</button><button id=back>Ack all</button></div>
<div id=conn class=hide></div>
<main>
<div id=rot class="card hide"><h2>New fleet WiFi password</h2><div class=kv id=rotkv></div><canvas id=rqr width=10 height=10></canvas>
<div class="mu mt" id=rotmsg></div><div class="row mt"><button id=rotx>Done</button></div></div>
<div id=login class="card hide"><h2>Sign in</h2><div class=row><input id=pw type=password placeholder=Password autocomplete=current-password class=grow>
<button id=lb>Login</button></div><div class=err id=le></div>
<div id=lhs class="mu mt hide"></div>
<div class="mu mt">One password for the whole fleet. STOP works without signing in. Password forgotten: USB <code>resetpw</code> on a node, or factory reset (hold BOOT 10 s within 2 min after power-on).</div></div>
<div id=app class=hide>
<section id=t-fleet class=hide>
<div class=card><div class=row><div class=grow><div class=big id=fsum>…</div><div class=mu id=fwhy></div></div></div>
<div class="acts mt"><button id=farm class=armb>ARM fleet</button><button id=fself>Self-test all</button><button id=fscan>Continuity all</button><button id=fbat>Battery all</button><button id=fdis>Disarm all</button><button id=fres>Command results</button></div>
<div id=fmsg class="mu mt"></div></div>
<div class=tiles id=tiles></div>
<div id=cmdres class="card hide mt"><h2>Command results</h2><div class=tw id=cmdt></div></div>
</section>
<section id=t-mesh class=hide>
<div class=card><h2>Mesh</h2><div id=mesh></div><div class=mu>Arrow = direction of the measured delivery ratio (HELLO frames received). Green &ge; 0.9, yellow &ge; 0.6, red below. The gold ring is the master.</div></div>
<div class=card><h2>Master election</h2><div class=kv id=mel></div><div class="tw mt" id=msc></div></div>
<div class=card><div class=row><h2 class=grow>Radio channel</h2><button id=chev>Re-evaluate channel</button></div><div class=kv id=mrad></div><div class="tw mt" id=mscan></div>
<div class="row mt"><span class=mu>Move the fleet to channel</span><select id=chsel><option>1</option><option>2</option><option>3</option><option>4</option><option>5</option><option>6</option><option>7</option><option>8</option><option>9</option><option>10</option><option>11</option><option>12</option><option>13</option></select><button id=chgo>Move</button></div><div id=chmsg class="mu mt"></div></div>
<div class=card><h2>Clock (fleet time)</h2><div class=tw id=mclk></div></div>
<div class=card><h2>Links</h2><div class=tw id=mlk></div></div>
</section>
<section id=t-show class=hide>
<div class=card><h2>Cues across the fleet</h2><div class=mu>One cue per line: <b>node</b> <b>jack</b> <b>seconds</b>, e.g. <code>3 5 12.5</code> = node #3, J5, 12.5 s after start. Up to 30 cues per node. Load sends each node its part; every node checks it. Start: the master picks one fleet time T 1.5 s ahead and every node starts its list at T on the fleet clock (all nodes within about a millisecond). A node that is not armed / not synced at T, or gets the start too late, does not start: the table below says so.</div>
<textarea id=scues placeholder="1 1 0&#10;3 1 0.5&#10;3 2 2.5"></textarea>
<div class="acts mt"><button id=sload>Load</button><button id=sarm class=armb>ARM fleet</button><button id=sgo class=armb>Start</button><button id=sclr>Clear</button><button id=sdis>Disarm all</button></div>
<div id=smsg class="mu mt"></div></div>
<div class=card><h2>Nodes</h2><div class=tw id=snodes></div></div>
</section>
<section id=t-alarms class=hide>
<div class=card><div class=row><h2 class=grow>Active alarms</h2><button id=aack>Acknowledge all</button></div><div id=alist></div></div>
<div class=card><div class=row><h2 class=grow>History (this node)</h2><label class=row><input type=checkbox id=asnd> sound + vibration</label><button id=atest>Test</button></div><div id=ahist></div></div>
</section>
<section id=t-log class=hide>
<div class=card><h2>Black box</h2><div class=mu>Every node keeps a log in its own flash (pulses, arm / disarm / STOP, self-tests, continuity, battery, faults, master changes, links and clock every minute, boots). Nothing is written to flash while a node is armed: the records wait in RTC memory. Collect them over the mesh into one timeline.</div>
<div class="row mt"><select id=lmax><option value=150>last 150 per node</option><option value=400 selected>last 400 per node</option><option value=2000>last 2000 per node</option></select>
<button id=lget>Collect from all nodes</button><button id=ljson>Download JSON</button><button id=lcsv>Download CSV</button></div>
<div class="row mt"><select id=lnode><option value=0>all nodes</option></select><select id=lcat><option value="">all kinds</option><option>pulse</option><option>stop</option><option>arm</option><option>disarm</option><option>fault</option><option>selftest</option><option>battery</option><option>cont</option><option>master</option><option>alarm</option><option>link</option><option>boot</option><option>fleet</option><option>ota</option></select></div>
<div id=lmsg class="mu mt"></div></div>
<div class=card><div class="tw ev" id=llist></div></div>
</section>
<section id=t-node>
<div class=card><div class=row><div class="grow big" id=nhead></div></div><div class=err id=fault></div>
<div id=nban></div><ol class="steps mt" id=steps></ol>
<div class="tst mt"><button id=scan class=sm>Continuity</button><button id=self class=sm>Self-test</button><button id=bat class=sm>Battery</button></div></div>
<div class=fire2>
<div class="card bdc"><div class=row><h2 class=grow>Channels (as on the node)</h2><button id=selok class=sm>All green</button><button id=selclr class=sm>Clear</button></div>
<div class=mu>LED side up, switch + USB at the top. Tap a jack to select it; the order of the taps is the firing order.</div>
<div class="board mt" id=board></div>
<div class="lgd mt"><span><i class="lc g"></i>e-match OK</span><span><i class="lc o"></i>plug, open</span><span><i class="lc r"></i>short / armed: will fire</span><span><i class="lc w"></i>fired</span><span><i class="lc c"></i>override</span><span><i class="lc b"></i>not measured</span><span><i class="lc x"></i>no plug</span></div></div>
<div class="card pl"><h2>How to fire the selection</h2>
<div class=seg id=mode><button data-m=0>Together</button><button data-m=1>Chain</button></div>
<div class="row mt" id=dly><span class=mu>Delay</span><input id=dv type=number inputmode=decimal min=0 step=any class=w90><select id=du><option value=1000>s</option><option value=1>ms</option></select><span class=mu>between channels</span></div>
<div class="mu mt" id=plant></div><div id=ldn></div></div>
<div class="card fa"><div class=row><div class="grow big sl" id=selt></div></div><div id=fst></div><div class=mt id=fact></div><div class="mu sl" id=nmsg></div></div>
</div>
<details><summary>Channel details (voltage, override)</summary><div><div class=tw id=chd></div><div class="mu mt">Override (disarmed, plugged channel only): fire it although the match reads open, or once more after it fired. One override = one pulse.</div></div></details>
<details><summary>Cue list as text (this node)</summary><div><div class=mu>One cue per line: seconds after start, jack 1-24. Load while disarmed, Start while armed; the node disarms when the list is done.</div>
<textarea id=cues placeholder="0 1&#10;2.5 2&#10;5 3"></textarea>
<div class="acts mt"><button id=ld>Load</button><button id=go class=armb>Start</button><button id=clr>Clear</button></div><div id=sq class="mu mt"></div></div></details>
<details><summary>Battery (loaded test)</summary><div class=kv id=btk></div></details>
<details><summary>Self-test</summary><div class=kv id=stk></div></details>
<details><summary>Device</summary><div class=kv id=dev></div></details>
<details><summary>Events</summary><div class=ev id=ev></div></details>
</section>
<section id=t-set class=hide>
<div class=card><h2>Add a node</h2><div class=mu>Power the new node (it opens its setup WiFi; do not save its setup page). Its setup page shows a <b>join code</b>. Type that code here: the node is only added if the code matches.</div>
<div class="row mt"><button id=cref>Search</button></div><div class="tw mt" id=cands></div></div>
<div class=card><h2>Phone hotspot / external WiFi</h2><div class=mu>Optional. The master joins this WiFi (a phone hotspot keeps its internet); the fleet moves to its channel and keeps its own WiFi. Phones on the hotspot open the fleet at <b>https://nodes.local/</b> or at the address below (saved in this browser). If the hotspot is gone, everything keeps working on the fleet WiFi.</div>
<div class="kv mt" id=hsk></div>
<div class="row mt"><input id=hss placeholder="Hotspot name (SSID)" maxlength=32 autocapitalize=off autocomplete=off class=grow><input id=hsp type=password placeholder="Password (empty = open)" maxlength=63 autocomplete=new-password class=grow></div>
<div class="row mt"><button id=hsset>Save hotspot</button><button id=hsclr>Clear hotspot</button><span id=hsm class=mu></span></div></div>
<div class=card><h2>Firmware update (whole fleet)</h2><div class=mu>Signed image (<code>.ota.bin</code>). This node checks it, then sends it to every member over the mesh; all switch together (~3 s outage). Never while armed.</div>
<div class="row mt"><input type=file id=ofile accept=".bin" class=grow><button id=oall>Update fleet</button></div>
<div class="prog mt"><i id=oprog></i></div><div id=omsg class="mu mt"></div><div class="tw mt" id=otab></div></div>
<div class=card><h2>Names</h2><div class=tw id=names></div></div>
<div class=card><h2>Remove a node / new fleet key</h2><div class=mu>Remove: the node forgets the fleet (factory reset). The fleet key, the <b>fleet WiFi password</b> and the <b>fleet certificate</b> change too, so the removed node can neither listen nor pose as the fleet. Its number is never used again. Afterwards every node restarts its WiFi once: every phone / PC joins the WiFi again with the new password (shown here, with a QR code), accepts the new certificate once and signs in again.</div>
<div class="row mt"><select id=rnum></select><input id=rpw type=password placeholder="Admin password (to confirm)" autocomplete=current-password class=grow></div>
<div class="row mt"><label><input type=checkbox id=rnpc> also change the admin password (asked for after the restart, over the new certificate)</label></div>
<div class="row mt"><button id=rgo>Remove</button><button id=rk>Rotate fleet key</button><label><input type=checkbox id=rka checked> with WiFi password + certificate</label></div><div id=rmsg class="mu mt"></div></div>
<div class=card><h2>Admin password (whole fleet)</h2><div class=row><input id=op type=password placeholder="Old password" autocomplete=current-password>
<input id=np type=password placeholder="New password (min 10)" autocomplete=new-password><button id=pwc>Change</button><span id=pwm class=mu></span></div>
<div class="mu mt">Every phone / PC signs in again after a change.</div></div>
<div class=card><h2>This node</h2><div class=row><span class=mu>Pulse ms</span><input id=pl class=w90 type=number inputmode=decimal min=2 max=15 step=0.5><button id=pls>Set</button></div>
<div class="row mt"><button id=bth class=hide>Set birth time from this device</button><a href=/cert.pem class=lnk>Fleet certificate</a><button id=lo>Logout</button></div>
<div class="mu mt">Factory reset (gives a node away / to take it over): power it on and hold its BOOT button for 10 s within the first 2 minutes (LED countdown), or USB <code>factoryreset YES</code>.</div></div>
</section>
</div></main>
<div id=sheet class="sheet hide"><div id=sbody></div></div>
<div id=dlg class='dlg hide' role=dialog aria-modal=true><div class=dbox><div id=dmsg></div><div class=row><button id=dno>Cancel</button><button id=dok>OK</button></div></div></div><div id=toast class="toast hide"></div>
<div class=stopbar><button class=stop id=stop>STOP</button></div>
<script nonce="%N%">
'use strict';
const $=i=>document.getElementById(i),HOLD_MS=900,STALE_MS=3000;
let csrf='',me=0,F=null,lastF=0,S=null,lastS=0,ws=null,wsOk=false,wsT=0,busyT=0,Fseq=0,wsBusy=false,pT=0,wsT0=0,tab='node',pollT=0,sheetN=0,holdEl=null,holdT=0,stopT=0,wl=null,actx=null,lastG='',cmdUntil=0,LOG=[],otaPoll=0,otaFile=null;
const ackSeen=new Set();
function esc(s){return String(s==null?'':s).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]))}
function buzz(p){try{navigator.vibrate&&navigator.vibrate(p)}catch(e){}}
// own confirmation dialog instead of the browser's confirm(): ask(text, okLabel) -> Promise<bool>
// (STOP stays above it; a second ask() cancels an open one; Escape cancels; focus starts on Cancel)
let askDone=null;
function ask(m,ok){if(askDone)askDone(false);return new Promise(res=>{let d=$('dlg');$('dmsg').textContent=m;$('dok').textContent=ok||'OK';d.classList.remove('hide');
let key=e=>{if(e.key=='Escape'){e.preventDefault();done(false)}};
let done=v=>{d.classList.add('hide');$('dok').onclick=$('dno').onclick=null;document.removeEventListener('keydown',key);askDone=null;res(v)};
askDone=done;$('dok').onclick=()=>done(true);$('dno').onclick=()=>done(false);document.addEventListener('keydown',key);$('dno').focus()})}
function toast(m){let t=$('toast');t.textContent=m;t.classList.remove('hide');clearTimeout(toast.t);toast.t=setTimeout(()=>t.classList.add('hide'),3500)}
function ago(s){s=Math.round(s);return s<60?s+' s':s<3600?Math.round(s/60)+' min':(s/3600).toFixed(1)+' h'}
function clock(agoS){let d=new Date(Date.now()-agoS*1000);return d.toLocaleTimeString()}
function qc(q){return q>=.9?'ok':q>=.6?'mid':'bad'}
function kv(id,a){$(id).innerHTML=a.map(x=>'<div><span>'+x[0]+'</span>'+x[1]+'</div>').join('')}
function show(a){$('login').classList.toggle('hide',!!a);$('app').classList.toggle('hide',!a)}
async function keepAwake(){try{if('wakeLock' in navigator&&!wl&&document.visibilityState=='visible'){wl=await navigator.wakeLock.request('screen');wl.addEventListener('release',()=>{wl=null})}}catch(e){}}
// requests over the open WebSocket (no new TLS connection for a command; the node answers {t:'r',id,s,b})
const WSR=['/api/cmd','/api/alarms/ack','/api/fire','/api/override','/api/arm','/api/scan','/api/selftest','/api/seqstart','/api/seqclear','/api/batt'];
let wsQ={},wsN=0;
function wsRpc(m,u,b){return new Promise(res=>{if(!(ws&&wsOk&&ws.readyState==1))return res(null);let id=++wsN,t=setTimeout(()=>{delete wsQ[id];res({s:0,b:{error:'no answer'}})},4000);
wsQ[id]=j=>{clearTimeout(t);delete wsQ[id];res(j)};try{ws.send('r '+id+' '+m+' '+u+'\n'+(b||''))}catch(e){clearTimeout(t);delete wsQ[id];res(null)}})}
// (a request that went out and got no answer is NOT sent again over HTTP: a command must never run twice)
async function post(u,b,h){if(!h&&WSR.includes(u)){let j=await wsRpc('POST',u,b);if(j&&j.s!=401)return{status:j.s,ok:j.s<300,json:async()=>j.b}}
let r;try{r=await fetch(u,{method:'POST',headers:Object.assign({'X-CSRF-Token':csrf,'Content-Type':'application/x-www-form-urlencoded'},h||{}),body:b||''})}catch(e){toast('no connection');return null}
if(r.status==401){show(0);wsClose()}return r}
async function jget(u,again){if(u=='/api/cmd'){let j=await wsRpc('GET',u);if(j&&j.s==200)return{s:200,j:j.b}}
// 12i: this node's status over the open socket (no request connection, no TLS session of its own); a busy answer (503)
// is final for this second, only no answer at all falls back to HTTPS
if(u=='/api/status'||u=='/api/nstat'){let j=await wsRpc('GET',u);if(j&&j.s&&j.s!=401)return{s:j.s,j:j.b||{}}}
let r;try{r=await fetch(u,{cache:'no-store'})}catch(e){return null}
if(r.status==503&&!again){await new Promise(z=>setTimeout(z,1000));return jget(u,1)}if(r.status==401){show(0);wsClose();return null}try{return {s:r.status,j:await r.json()}}catch(e){return {s:r.status,j:{}}}}
// ---------- WiFi QR code (byte mode, versions 1-6, EC level L) ----------
function qrEnc(s){
const EC=[0,10,16,26,18,24,16],NB=[0,1,1,1,2,2,4];
let d=[...new TextEncoder().encode(s)],v=1,dc,raw;
const rawM=v=>{let r=(16*v+128)*v+64;if(v>=2){let a=(v/7|0)+2;r-=(25*a-10)*a-55}return r};
for(;;v++){if(v>6)throw Error('qr: text too long');raw=rawM(v)>>3;dc=raw-EC[v]*NB[v];if(d.length+2<=dc)break}
let bits=[];const put=(x,n)=>{for(let i=n-1;i>=0;i--)bits.push(x>>>i&1)};
put(4,4);put(d.length,8);d.forEach(b=>put(b,8));put(0,Math.min(4,dc*8-bits.length));put(0,(8-bits.length%8)%8);
for(let p=0xEC;bits.length<dc*8;p^=0xEC^0x11)put(p,8);
let dat=[];for(let i=0;i<bits.length;i+=8){let b=0;for(let j=0;j<8;j++)b=b<<1|bits[i+j];dat.push(b)}
const mul=(x,y)=>{let z=0;for(let i=7;i>=0;i--){z=(z<<1)^((z>>>7)*0x11D);z^=(y>>>i&1)*x}return z};
let e=EC[v],dv=new Array(e).fill(0);dv[e-1]=1;for(let i=0,r=1;i<e;i++){for(let j=0;j<e;j++){dv[j]=mul(dv[j],r);if(j+1<e)dv[j]^=dv[j+1]}r=mul(r,2)}
const rem=a=>{let r=new Array(e).fill(0);a.forEach(b=>{let f=b^r.shift();r.push(0);dv.forEach((c,i)=>r[i]^=mul(c,f))});return r};
let nb=NB[v],ns=nb-raw%nb,sl=(raw/nb)|0,blk=[],k=0;
for(let i=0;i<nb;i++){let b=dat.slice(k,k+sl-e+(i<ns?0:1));k+=b.length;let c=rem(b);if(i<ns)b.push(0);blk.push(b.concat(c))}
let cw=[];for(let i=0;i<blk[0].length;i++)blk.forEach((b,j)=>{if(i!=sl-e||j>=ns)cw.push(b[i])});
let n=v*4+17,M=new Uint8Array(n*n),F=new Uint8Array(n*n);
const set=(x,y,b)=>{M[y*n+x]=b?1:0;F[y*n+x]=1};
for(let i=0;i<n;i++){set(6,i,i%2==0);set(i,6,i%2==0)}
[[3,3],[n-4,3],[3,n-4]].forEach(([x,y])=>{for(let dy=-4;dy<=4;dy++)for(let dx=-4;dx<=4;dx++){let X=x+dx,Y=y+dy,q=Math.max(Math.abs(dx),Math.abs(dy));if(X>=0&&X<n&&Y>=0&&Y<n)set(X,Y,q!=2&&q!=4)}});
if(v>1)for(let dy=-2;dy<=2;dy++)for(let dx=-2;dx<=2;dx++)set(n-7+dx,n-7+dy,Math.max(Math.abs(dx),Math.abs(dy))!=1);
const fmt=mk=>{let r=mk;for(let i=0;i<10;i++)r=(r<<1)^((r>>>9)*0x537);let b=(mk<<10|r)^0x5412,g=i=>b>>>i&1;
for(let i=0;i<6;i++)set(8,i,g(i));set(8,7,g(6));set(8,8,g(7));set(7,8,g(8));for(let i=9;i<15;i++)set(14-i,8,g(i));
for(let i=0;i<8;i++)set(n-1-i,8,g(i));for(let i=8;i<15;i++)set(8,n-15+i,g(i));set(8,n-8,1)};
fmt(0);
let i=0;for(let r=n-1;r>=1;r-=2){if(r==6)r=5;for(let vt=0;vt<n;vt++)for(let j=0;j<2;j++){let x=r-j,y=((r+1)&2)==0?n-1-vt:vt;
if(!F[y*n+x]&&i<cw.length*8){M[y*n+x]=cw[i>>>3]>>>(7-(i&7))&1;i++}}}
const MF=[(x,y)=>(x+y)%2==0,(x,y)=>y%2==0,(x,y)=>x%3==0,(x,y)=>(x+y)%3==0,(x,y)=>((x/3|0)+(y/2|0))%2==0,
(x,y)=>x*y%2+x*y%3==0,(x,y)=>(x*y%2+x*y%3)%2==0,(x,y)=>((x+y)%2+x*y%3)%2==0];
const app=mk=>{for(let y=0;y<n;y++)for(let x=0;x<n;x++)if(!F[y*n+x]&&MF[mk](x,y))M[y*n+x]^=1};
const pen=()=>{let p=0,dk=0;const at=(x,y,t)=>t?M[x*n+y]:M[y*n+x];
for(let t=0;t<2;t++)for(let y=0;y<n;y++){let run=1,w='';for(let x=0;x<n;x++){let c=at(x,y,t);w+=c;if(x&&c==at(x-1,y,t)){run++;if(run==5)p+=3;else if(run>5)p++}else run=1}
for(let q=w.indexOf('1011101');q>=0;q=w.indexOf('1011101',q+1)){if(w.substr(q-4,4)=='0000'||w.substr(q+7,4)=='0000'||q<4||q+11>n)p+=40}}
for(let y=0;y<n-1;y++)for(let x=0;x<n-1;x++){let c=M[y*n+x];if(c==M[y*n+x+1]&&c==M[(y+1)*n+x]&&c==M[(y+1)*n+x+1])p+=3}
M.forEach(c=>dk+=c);return p+10*(Math.abs(dk*20-n*n*10)/(n*n)|0)};
let best=0,bp=1e9;for(let mk=0;mk<8;mk++){app(mk);fmt(mk);let p=pen();if(p<bp){bp=p;best=mk}app(mk)}
app(best);fmt(best);return{n,m:M}}

function draw(t,id){let q=qrEnc(t),c=$(id),s=Math.max(4,Math.floor(260/(q.n+8))),z=(q.n+8)*s,g;c.width=c.height=z;g=c.getContext('2d');
g.fillStyle='#fff';g.fillRect(0,0,z,z);g.fillStyle='#000';for(let y=0;y<q.n;y++)for(let x=0;x<q.n;x++)if(q.m[y*q.n+x])g.fillRect((x+4)*s,(y+4)*s,s,s)}
// ---------- session, WebSocket push, polling fallback ----------
// @@DAPPLY@@ push deltas (node: wsdelta.cpp): plain values replace, objects merge, {"@":[...]} merges into the array
// element with the same first key (num / id), {"~":v} replaces; false = cannot apply (the page asks for a full record)
function dApply(o,d,root){for(const k in d){if(root&&(k=='t'||k=='seq'||k=='base'||k=='ms'))continue;const v=d[k],x=o[k];
if(v&&typeof v=='object'&&!Array.isArray(v)){if('~' in v){o[k]=v['~']}else if(Array.isArray(v['@'])){if(!Array.isArray(x))return false;
for(const e of v['@']){const ik=Object.keys(e)[0],t=x.find(y=>y&&y[ik]===e[ik]);if(!t||!dApply(t,e,false))return false}}
else{if(!x||typeof x!='object'||Array.isArray(x)||!dApply(x,v,false))return false}}else o[k]=v}return true}
// @@DAPPLY_END@@
async function autoLogin(){try{let r=await fetch('/api/login',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'password='});return r.ok}catch(e){return false}}
let autoN=0;async function start(){let r=await jget('/api/session');if(!r)return setTimeout(start,2000);if(r.s!=200){if(r.s==401&&autoN++<3&&await autoLogin())return setTimeout(start,200);show(0);loginHs();return}autoN=0;csrf=r.j.csrf;me=r.j.self;show(1);wsOpen();pollFleet();setTimeout(pwAfterCheck,500)}
// one socket at a time (review 12h: a slow ticket fetch let the 500 ms timer start a second one, which then held a slot
// of its own); every handler checks that its socket is still the current one
async function wsOpen(){if(ws||wsBusy)return;wsBusy=true;let t;try{t=await jget('/api/wsticket')}finally{wsBusy=false}if(ws)return;
// every live slot of this node taken: "busy, retry" -- no polling meanwhile (it would take the heap the four need)
if(t&&t.s==503&&t.j.busy){busyT=Date.now()+(t.j.retryS||5)*1000+Math.random()*1000;wsT=Date.now();conn();return}
if(!t||t.s!=200||!t.j.ticket){wsT=Date.now();return}
let s;try{s=new WebSocket((location.protocol=='https:'?'wss://':'ws://')+location.host+'/ws')}catch(e){wsT=Date.now();return}
ws=s;Fseq=0;wsT0=Date.now();
s.onopen=()=>{if(s!==ws)return s.close();s.send('t '+t.j.ticket);wsOk=true;pT=Date.now()};
s.onmessage=e=>{if(s!==ws)return;let j;try{j=JSON.parse(e.data)}catch(x){return}
// keep-alive also from here: timers of a hidden tab are throttled, messages are not (the node frees a silent slot after 20 s)
if(Date.now()-pT>5000){pT=Date.now();try{s.send('p')}catch(x){}}
if(j.t=='r'){wsQ[j.id]&&wsQ[j.id](j);return}if(j.t=='auth'){wsClose();start();return}
if(j.t=='busy'){busyT=Date.now()+(j.retryS||5)*1000+Math.random()*1000;conn();return}
// a delta of the previous record (seq = base + 1), merged into a copy; anything else: ask for the full record
if(j.t=='d'){let C=F&&Fseq&&j.base===Fseq?(window.structuredClone?structuredClone(F):JSON.parse(JSON.stringify(F))):null;
if(!C||!dApply(C,j,true)){Fseq=0;try{s.send('f')}catch(x){}return}Fseq=j.seq;busyT=0;onFleet(C);return}
if(j.nodes){Fseq=j.seq||0;busyT=0;onFleet(j)}};
s.onclose=()=>{if(s!==ws)return;ws=null;wsOk=false;wsT=Date.now()};s.onerror=()=>{}}
function wsClose(){if(ws){try{ws.close()}catch(e){}}ws=null;wsOk=false}
async function pollFleet(){pollT=Date.now();let r=await jget('/api/fleet');if(r&&r.s==200&&r.j.nodes&&!(wsOk&&Fseq&&Date.now()-lastF<8000)){Fseq=0;onFleet(r.j)}}
setInterval(()=>{if(ws&&wsOk&&ws.readyState==1&&Date.now()-pT>4000)try{pT=Date.now();ws.send('p')}catch(e){}},5000);
setInterval(()=>{jget('/api/session').then(r=>{if(r&&r.s==200)csrf=r.j.csrf})},240000);
setInterval(()=>{let n=Date.now();if($('app').classList.contains('hide'))return;
if(!ws&&n-wsT>3000&&n>busyT)wsOpen();
// polling only without a socket, or when an open one stays silent for 8 s (12h: a page that polled while its socket
// waited for the first record kept a TLS session of its own open, and the node then lacked the heap for that record)
if(n>busyT&&(!ws||n-Math.max(lastF,wsT0)>8000)&&n-pollT>1000)pollFleet();
if(tab=='node'&&n-lastS>900&&n>busyT)nodeTick();
// no answer from this node for 3 s: FIRE / ARM are hidden (a stale view must never be fired from)
if(tab=='node'&&nOk&&n-nOk>STALE_MS){$('fact').classList.add('hide');if(holdEl&&$('fact').contains(holdEl))holdEnd();$('nmsg').textContent='NO ANSWER from the node for '+Math.round((n-nOk)/1000)+' s: FIRE hidden'}conn()},500);
function stale(){return !lastF||Date.now()-lastF>STALE_MS}
function conn(){let c=$('conn');if(Date.now()<busyT){c.textContent='This node already serves 4 live screens: retrying in a few seconds (or join the WiFi of another node)'+(lastF?' — data '+Math.round((Date.now()-lastF)/1000)+' s old':'');c.classList.remove('hide')}else if(lastF&&stale()){c.textContent='NO CONNECTION to the fleet — data '+Math.round((Date.now()-lastF)/1000)+' s old';c.classList.remove('hide')}else c.classList.add('hide');
$('hsub').textContent=(F?F.ssid+' · ':'')+(wsOk?'live':'polling')+(F&&F.web?' · '+F.web.ws+' live client(s) here':'')}
// ---------- fleet state ----------
function nodeOf(n){return F&&F.nodes.find(x=>x.num==n)}
function onFleet(j){if(!j.alarmLog&&F&&F.alarmLog)j.alarmLog=F.alarmLog;F=j;lastF=Date.now();hsSave();renderHead();alarmsCheck();if(tab=='fleet')renderFleet();if(tab=='mesh')renderMesh();if(tab=='alarms')renderAlarms();if(tab=='show')renderShow();if(tab=='set')renderSet();if(sheetN)renderSheet()}
function renderHead(){let m=nodeOf(F.master),pres=F.nodes.filter(x=>x.status=='present').length,act=F.nodes.filter(x=>x.status!='removed').length;
$('hn').textContent=F.ssid||'Fleet';let st=fleetState();let b=$('hb');b.textContent=st;b.className='badge '+(st=='ARMED'?'ARMED':st=='SAFE'?'SAFE':st=='FAULT'?'FAULT':'BOOT');
$('fsum').textContent='Master #'+F.master+(m?' '+m.name:'')+' · '+pres+' of '+act+' present';$('fwhy').textContent=F.reason+' · epoch '+F.epoch+(F.liveLock?' · live lock':'')}
function fleetState(){let a=F.nodes.filter(x=>x.status=='present');if(a.some(x=>x.state=='ARMED'))return 'ARMED';if(a.some(x=>(x.live||[]).length))return 'LIVE';if(a.length&&a.every(x=>x.state=='FAULT'))return 'FAULT';return a.length?'SAFE':'…'}
function tileHtml(x){let cl='tile '+x.status+(x.state=='ARMED'?' armed':''),l=x.link||{},q=l.weakest!=null?l.weakest:0;
let h='<button class="'+cl+'" data-n='+x.num+'><div class=row><span class=n>#'+x.num+'</span>'+(x.role=='master'&&x.status=='present'?'<span class=mb>MASTER</span>':'')+(x.self?'<span class=chip>this node</span>':'')+(x.led&&x.status=='present'?'<span class=hls title="'+esc(ledTitle(x.led))+'"><i class=hl data-led='+x.num+' data-h=0></i><i class=hl data-led='+x.num+' data-h=1></i></span>':'')+'</div>';
h+='<div class=nm>'+esc(x.name)+'</div><div><span class="st '+x.status+'">'+x.status+'</span> '+(x.state&&x.status=='present'?'<span class="badge '+x.state+'">'+x.state+'</span>':'')+'</div>';
if(x.status=='missing')h+='<div class=err>gone for '+ago(x.lastSeenS||0)+'</div>';
if(x.state&&x.status=='present'){h+='<div>'+(x.vsysRest?x.vsysRest.toFixed(2)+' V':'no battery')+(x.tempC!=null?' · '+x.tempC+' °C':'')+'</div>';
h+='<div>channels '+(x.channels?x.channels.ok+' ok / '+x.channels.plugged+' plugged':'-')+'</div>';
if((x.live||[]).length)h+='<div class=err>'+x.live.join(', ')+'</div>';
if(!stale())h+='<div><span class=idb data-idn='+x.num+'>identify</span></div>';
let c=x.clock||{};h+='<div class=mu>'+(x.role=='master'?'clock reference':c.synced?'clock '+(c.residualUs!=null?(c.residualUs/1000).toFixed(2)+' ms':'synced'):'<span class=err>not synced</span>')+'</div>';
h+='<div class=mu>build '+esc(x.build||'?')+(x.buildMismatch?' <span class=err>differs</span>':'')+'</div>';
if((x.faults||[]).length)h+='<div class=mu>'+x.faults.map(esc).join(', ')+'</div>'}
if(l.links!=null){h+='<div class=mu>'+l.links+' link(s)'+(l.links?', weakest '+q.toFixed(2)+(l.rssiMin?' / '+l.rssiMin+' dBm':''):'')+(l.hops>1?' · via #'+l.via:'')+'</div><div class=bar><i class="b-'+qc(q)+'" data-w="'+Math.round(q*100)+'"></i></div>'}
return h+'</button>'}
function bars(root){root.querySelectorAll('[data-w]').forEach(e=>e.style.width=e.dataset.w+'%')}
function renderFleet(){let t=$('tiles');t.innerHTML=F.nodes.map(tileHtml).join('');bars(t);ledTick();if(Date.now()<cmdUntil)loadCmd()}
$('tiles').addEventListener('click',e=>{let i=e.target.closest('[data-idn]');if(i){e.stopPropagation();cmd(+i.dataset.idn,'identify');return}let b=e.target.closest('[data-n]');if(b)openSheet(+b.dataset.n)});
// ---------- head LED mirror (phase 7): the node reports its pattern codes; LP / LFL are generated from ledpat.h ----------
const LP=[[0,0,0,[0,0,0],[0,0,0],"off"],[0,0,0,[0,0,16],[0,0,0],"boot"],[0,0,0,[0,16,0],[0,0,0],"safe"],[0,0,0,[16,16,0],[0,0,0],"self-test failed"],[0,0,0,[0,8,16],[0,0,0],"busy"],[1,125,62,[48,0,0],[16,16,16],"press BOOT to arm"],[1,500,250,[48,0,0],[4,0,0],"ARMED"],[1,500,250,[16,0,16],[0,0,0],"FAULT"],[1,1000,500,[24,6,0],[0,16,0],"battery too low to arm"],[1,500,250,[16,16,16],[0,0,0],"factory reset countdown"],[3,3000,0,[16,16,16],[0,0,0],"setup mode"],[0,0,0,[0,16,0],[0,0,0],"member, good link"],[0,0,0,[0,0,16],[0,0,0],"master"],[1,1000,500,[16,16,0],[0,0,0],"weak link"],[1,250,125,[24,0,0],[0,0,0],"alone: fleet not found"],[2,500,0,[16,0,16],[0,0,0],"firmware update"],[4,0,0,[16,16,16],[0,0,0],"node number"]],LFL=[[0,60,[40,40,40],1],[250,60,[40,40,40],2],[500,60,[0,24,24],4],[700,60,[0,24,24],4]],LGRID=2000,LIH=250,LPI={LP_OFF:0,LP_BOOT:1,LP_SAFE:2,LP_SELFTEST_FAIL:3,LP_BUSY:4,LP_ARM_PENDING:5,LP_ARMED:6,LP_FAULT:7,LP_BATT_LOW:8,LP_FRESET:9,LP_SETUP:10,LP_MEMBER:11,LP_MASTER:12,LP_WEAK:13,LP_ALONE:14,LP_OTA:15,LP_NUMBER:16},LF={LF_SYNC:1,LF_MASTER:2,LF_CLIENT:4,LF_IDENT:8,LF_IDENT_ALL:16};
const lsc=(c,n,d)=>c.map(v=>Math.floor(v*n/d));  // integer maths exactly as ledpat_scale()
function numOn(n,t){if(t<500)return false;t-=500;let te=Math.floor(n/10),on=n%10;if(t<te*1000)return t%1000<700;t-=te*1000;if(t<400)return false;t-=400;if(t<on*500)return t%500<150;return false}
function lpRgb(p,t,num,tn){let r=LP[p]||LP[0],x=r[1]?t%r[1]:0,a=r[3];switch(r[0]){case 1:return x<r[2]?a:r[4];case 2:return lsc(a,x,r[1]);case 3:{let h=Math.floor(r[1]/2),lv=x<h?x:r[1]-x;return lsc(a,100+Math.floor(900*lv/h),1000)}case 4:return numOn(num,tn)?a:[0,0,0];default:return a}}
function ledEval(L,h,t,g,tn){if(h==0){if((L.f&LF.LF_IDENT_ALL)&&!(Math.floor(g/LIH)&1)&&L.h0!=LPI.LP_ARMED&&L.h0!=LPI.LP_ARM_PENDING)return [32,32,32];return lpRgb(L.h0,t)}
if(L.f&LF.LF_IDENT)return Math.floor(g/LIH)&1?[0,0,0]:[32,32,32];let m=g%LGRID;for(let q of LFL)if((L.f&q[3])&&m>=q[0]&&m<q[0]+q[1])return q[2];return lpRgb(L.h1,g,L.n,tn)}
function ledTitle(L){let f=[['LF_SYNC','sync flash'],['LF_MASTER','master flash'],['LF_CLIENT','client connected'],['LF_IDENT','IDENTIFY']].filter(a=>L.f&LF[a[0]]).map(a=>a[1]);return 'head 0: '+(LP[L.h0]||LP[0])[5]+' · head 1: '+(LP[L.h1]||LP[0])[5]+(f.length?' + '+f.join(', '):'')}
const numT={};
function ledTick(){if(!F||(tab!='fleet'&&tab!='node'))return;let now=Date.now(),g=((F.fleetMs||0)+(now-lastF))>>>0;document.querySelectorAll('[data-led]').forEach(e=>{let x=nodeOf(+e.dataset.led);if(!x||!x.led)return;
let L={h0:x.led.h0,h1:x.led.h1,f:x.led.f,n:x.num};if(L.h1==LPI.LP_NUMBER){if(!numT[x.num])numT[x.num]=now}else delete numT[x.num];
let c=ledEval(L,+e.dataset.h,now>>>0,g,numT[x.num]?now-numT[x.num]:0);e.style.background='rgb('+c.map(v=>Math.min(255,v*8)).join(',')+')'})}
setInterval(ledTick,40);
// ---------- remote commands (through the master) ----------
async function cmd(node,text,extra){let r=await post('/api/cmd','node='+node+'&cmd='+encodeURIComponent(text)+(extra||''));if(!r)return false;let j={};try{j=await r.json()}catch(e){}
if(r.status==202){toast('sent: '+text+' → '+(node=='all'?'all nodes':'#'+node));cmdUntil=Date.now()+15000;$('cmdres').classList.remove('hide');setTimeout(loadCmd,600);return true}
toast('refused: '+(j.error||r.status));return false}
async function loadCmd(){let r=await jget('/api/cmd');if(!r||!r.j.results)return;let h='<table><tr><th>id</th><th>node</th><th>state</th><th>result</th><th>age</th></tr>';
r.j.results.slice(0,12).forEach(x=>{h+='<tr><td>'+esc(x.rid)+'</td><td>#'+esc(x.node)+'</td><td>'+esc(x.status)+'</td><td>'+esc(x.msg)+'</td><td>'+ago((x.ageMs||0)/1000)+'</td></tr>'});$('cmdt').innerHTML=h+'</table>'}
$('farm').onclick=()=>{keepAwake();ask('ARM every present node? Each runs its own checks.','ARM').then(k=>{if(k)cmd('all','arm')})};
$('fself').onclick=()=>cmd('all','selftest');$('fscan').onclick=()=>cmd('all','scan');$('fbat').onclick=()=>cmd('all','batt');
$('fdis').onclick=()=>cmd('all','disarm');$('fres').onclick=()=>{$('cmdres').classList.toggle('hide');loadCmd()};
// ---------- node sheet ----------
function openSheet(n){sheetN=n;$('sheet').classList.remove('hide');renderSheet()}
function closeSheet(){sheetN=0;$('sheet').classList.add('hide');holdEnd()}
$('sheet').addEventListener('click',e=>{if(e.target.id=='sheet')closeSheet()});
function renderSheet(){let x=nodeOf(sheetN);if(!x){closeSheet();return}if(holdEl)return;let armed=x.state=='ARMED',old=stale(),pres=x.status=='present',c=x.clock||{},l=x.link||{};
let h='<div class=row><div class="grow big">#'+x.num+' '+esc(x.name)+'</div><button id=sx>Close</button></div><div class=mu>'+esc(x.id)+' · '+x.status+(x.role=='master'?' · master':'')+'</div>';
h+='<div class="kv mt">'+[['State',x.state||'-'],['Live',(x.live||[]).join(', ')||'-'],['Battery (rest)',x.vsysRest?x.vsysRest.toFixed(2)+' V':'-'],['Temperature',x.tempC!=null?x.tempC+' °C':'-'],
['Channels ok / plugged',x.channels?x.channels.ok+' / '+x.channels.plugged:'-'],['Clock',x.role=='master'?'reference':c.synced?(c.residualUs!=null?(c.residualUs/1000).toFixed(3)+' ms':'synced')+(c.rttUs?' · RTT '+(c.rttUs/1000).toFixed(2)+' ms':''):'not synced'],
['Links',l.links!=null?l.links+' (best '+(l.best||0).toFixed(2)+', weakest '+(l.weakest||0).toFixed(2)+')':'-'],['Route',l.hops==1?'direct (q '+(l.pathQ||0).toFixed(2)+')':l.hops?l.hops+' hops via #'+l.via+' (q '+(l.pathQ||0).toFixed(2)+')':x.self?'this node':'-'],
['Score',l.score!=null?l.score.toFixed(2):'-'],['Last STOP',x.stopLatUs!=null?(x.stopLatUs/1000).toFixed(2)+' ms after the origin':'-'],['Build',esc(x.build||'-')+(x.buildMismatch?' (differs)':'')],['Fault',esc(x.fault||(x.faults||[]).join(', ')||'-')]].map(a=>'<div><span>'+a[0]+'</span>'+a[1]+'</div>').join('')+'</div>';
if(pres&&!old){h+='<div class="acts mt"><button data-c=arm class=armb'+(x.state!='SAFE'?' disabled':'')+'>ARM</button><button data-c=disarm>Disarm</button><button data-c=selftest>Self-test</button><button data-c=scan>Continuity</button><button data-c=batt>Battery</button><button data-c="seq clear">Clear cues</button><button data-c=identify>Identify</button></div>';
h+='<div class="row mt"><span class=mu>Fire jack</span><select id=sfj>'+[...Array(24)].map((_,i)=>'<option value='+i+'>J'+(i+1)+'</option>').join('')+'</select>'+(armed?'<button class=firebtn id=sfire><span>HOLD TO FIRE</span></button>':'<span class=mu>(armed only)</span>')+'</div>';
h+='<div class="row mt"><input id=snm maxlength=15 placeholder="new name" class=w150><button id=snms>Rename</button></div>'}
else h+='<div class="mu mt">'+(old?'No connection: commands are off.':'The node is not present: no commands.')+'</div>';
$('sbody').innerHTML=h;$('sx').onclick=closeSheet;
$('sbody').querySelectorAll('[data-c]').forEach(b=>b.onclick=()=>{let c=b.dataset.c;if(c=='arm'){ask('ARM node #'+x.num+'?','ARM').then(k=>{if(k)cmd(x.num,c)});return}cmd(x.num,c)});
let f=$('sfire');if(f){f.addEventListener('pointerdown',ev=>{ev.preventDefault();holdStart(f,()=>cmd(x.num,'fire '+$('sfj').value))});f.addEventListener('contextmenu',e=>e.preventDefault())}
let rn=$('snms');if(rn)rn.onclick=()=>{let v=$('snm').value.replace(/[^A-Za-z0-9_-]/g,'_');if(v)cmd(x.num,'name '+v)}}
function holdStart(el,fn){if(stale())return;keepAwake();holdEnd();holdEl=el;el.classList.add('hold');buzz(20);holdT=setTimeout(()=>{let e=holdEl;holdEnd();if(!e||stale())return;buzz([80,40,80]);fn()},HOLD_MS)}
function holdEnd(){clearTimeout(holdT);if(holdEl)holdEl.classList.remove('hold');holdEl=null}
['pointerup','pointercancel','pointerleave'].forEach(t=>document.addEventListener(t,holdEnd));
// ---------- mesh ----------
function renderMesh(){let ns=F.nodes.filter(x=>x.status!='removed'&&x.status!='never'),N=ns.length,W=560,H=N>6?520:440,cx=W/2,cy=H/2,R=Math.min(W,H)/2-60,P={};
ns.forEach((x,i)=>{let a=-Math.PI/2+i*2*Math.PI/Math.max(1,N);P[x.num]=[cx+R*Math.cos(a),cy+R*Math.sin(a)]});
let s='<svg viewBox="0 0 '+W+' '+H+'" xmlns="http://www.w3.org/2000/svg"><defs>'+['ok','mid','bad'].map(k=>'<marker id=m'+k+' viewBox="0 0 10 10" refX=9 refY=5 markerWidth=5 markerHeight=5 orient=auto><path d="M0 0L10 5L0 10z" fill="'+col(k)+'"/></marker>').join('')+'</defs>';
(F.links||[]).forEach(l=>{let a=P[l[0]],b=P[l[1]];if(!a||!b)return;let dx=b[0]-a[0],dy=b[1]-a[1],d=Math.hypot(dx,dy)||1,ox=-dy/d*5,oy=dx/d*5,k=qc(l[2]/100),sh=30/d;
let x1=a[0]+dx*sh+ox,y1=a[1]+dy*sh+oy,x2=b[0]-dx*sh+ox,y2=b[1]-dy*sh+oy;
s+='<line x1="'+x1.toFixed(1)+'" y1="'+y1.toFixed(1)+'" x2="'+x2.toFixed(1)+'" y2="'+y2.toFixed(1)+'" stroke="'+col(k)+'" stroke-width="'+(k=='ok'?3:k=='mid'?2.5:2)+'" marker-end="url(#m'+k+')"/>';
s+='<text x="'+((x1+x2)/2+ox*1.6).toFixed(1)+'" y="'+((y1+y2)/2+oy*1.6+4).toFixed(1)+'" text-anchor=middle font-size=13>'+l[2]+'%</text>'});
ns.forEach(x=>{let p=P[x.num],m=x.num==F.master,fc=x.status=='present'?(x.state=='ARMED'?'#ff2d55':'#1f6f3a'):'#5a1d1d';
if(m)s+='<circle cx="'+p[0]+'" cy="'+p[1]+'" r="29" fill="none" stroke="#e0a800" stroke-width="5"/>';
s+='<circle cx="'+p[0]+'" cy="'+p[1]+'" r="23" fill="'+fc+'" stroke="#888" stroke-width="2"'+(x.status!='present'?' stroke-dasharray="4 3"':'')+'/>';
s+='<text x="'+p[0]+'" y="'+(p[1]+5)+'" text-anchor=middle font-weight=800 font-size=16 fill="#fff">'+x.num+'</text>';
s+='<text x="'+p[0]+'" y="'+(p[1]+(p[1]<cy?-36:46))+'" text-anchor=middle>'+esc(x.name)+(m?' (master)':'')+'</text>'});
$('mesh').innerHTML=s+'</svg>';
kv('mel',[['Master','#'+F.master+' (epoch '+F.epoch+')'],['Why',esc(F.reason)],['Last decision',esc(F.why||'-')],['Master for',ago(F.masterForS||0)],['Changes since boot',F.changes],['Live lock',F.liveLock?'yes: no master change while live':'no'],['Challenger',F.challenger?'#'+F.challenger+' for '+F.challengerForS+' s (takeover after 20 s, 25 % better)':'none'],['Fleet time',F.synced?(F.fleetMs/1000).toFixed(1)+' s':'not synced']]);
let h='<table><tr><th>node</th><th>quality (1/ETX)</th><th>worst ETX</th><th>mean ETX</th><th>penalty</th><th>reaches</th></tr>';
(F.scores||[]).forEach((x,i)=>{h+='<tr><td>#'+x.num+(x.num==F.master?' <span class=mb>M</span>':'')+(i==0?' best':'')+'</td><td class="q-'+qc(x.q)+'">'+x.q.toFixed(3)+'</td><td>'+x.worstEtx+'</td><td>'+x.meanEtx+'</td><td>'+x.penalty+'</td><td>'+x.reach+'</td></tr>'});$('msc').innerHTML=h+'</table><div class=mu>Score = the worst path to every present node (both link directions, up to 2 relays), x1.5 for FAULT or a low battery. A challenger must be 25 % better for 20 s; never while live.</div>';
h='<table><tr><th>node</th><th>synced</th><th>offset (residual)</th><th>RTT</th><th>last STOP</th></tr>';
F.nodes.filter(x=>x.state).forEach(x=>{let c=x.clock||{};h+='<tr><td>#'+x.num+'</td><td>'+(x.role=='master'?'reference':c.synced?'<span class=okc>yes</span>':'<span class=err>no</span>')+'</td><td>'+(c.residualUs!=null?(c.residualUs/1000).toFixed(3)+' ms':'-')+'</td><td>'+(c.rttUs?(c.rttUs/1000).toFixed(2)+' ms':'-')+'</td><td>'+(x.stopLatUs!=null?(x.stopLatUs/1000).toFixed(2)+' ms':'-')+'</td></tr>'});$('mclk').innerHTML=h+'</table>';
h='<table><tr><th>from</th><th>to</th><th>delivery</th><th>back</th><th>RSSI at to</th></tr>';
(F.links||[]).forEach(l=>{let r=(F.links||[]).find(m=>m[0]==l[1]&&m[1]==l[0]);if(l[0]>l[1]&&r)return;h+='<tr><td>#'+l[0]+'</td><td>#'+l[1]+'</td><td class="q-'+qc(l[2]/100)+'">'+l[2]+' %</td><td'+(r?' class="q-'+qc(r[2]/100)+'">'+r[2]+' %':'>-')+'</td><td>'+l[3]+' dBm</td></tr>'});$('mlk').innerHTML=h+'</table>';renderRadio()}
function col(k){return k=='ok'?'#3fb950':k=='mid'?'#e3b341':'#ff6a69'}
// ---------- alarms ----------
// Alarm sound: off by default except on a real node (HTTPS); one short beep sequence per NEW alarm id, at most
// one sequence per 30 s, never repeating; acknowledging or "Sound off" stops it at once.
function sndOn(){let v=null;try{v=localStorage.getItem('ofw_snd')}catch(e){}return v==null?location.protocol=='https:':v==='1'}
function sndSet(on){try{localStorage.setItem('ofw_snd',on?'1':'0')}catch(e){}if(!on)sndStop();$('asnd').checked=on;$('bmute').textContent=on?'Mute':'Unmute'}
let sndOsc=[],sndLast=0;
function sndStop(){sndOsc.forEach(o=>{try{o.stop()}catch(e){}});sndOsc=[];try{navigator.vibrate&&navigator.vibrate(0)}catch(e){}}
function alarmsCheck(){let act=(F.alarms||[]).filter(a=>a.active),un=act.filter(a=>!a.acked),c=$('acnt');c.textContent=un.length;c.classList.toggle('hide',!un.length);
let b=$('banner');if(un.length){b.classList.remove('hide');b.classList.toggle('warn',un.every(a=>/link|clock|firmware|master changed/.test(a.type)));$('bt').textContent=un.length+' alarm'+(un.length>1?'s':'')+': '+un[0].text}else b.classList.add('hide');
let nw=un.filter(a=>!ackSeen.has(a.id));if(nw.length){nw.forEach(a=>ackSeen.add(a.id));if(alarmsCheck.init&&Date.now()-sndLast>30000)alert2()}alarmsCheck.init=1}
function alert2(force){if(!force&&!sndOn())return;sndLast=Date.now();sndStop();buzz([200,100,200]);try{if(!actx)return;let t=actx.currentTime;[0,.25,.5].forEach(d=>{let o=actx.createOscillator(),g=actx.createGain();o.frequency.value=880;g.gain.setValueAtTime(.25,t+d);g.gain.setValueAtTime(0,t+d+.15);o.connect(g);g.connect(actx.destination);o.start(t+d);o.stop(t+d+.16);sndOsc.push(o)})}catch(e){}}
document.addEventListener('pointerdown',()=>{try{if(!actx)actx=new (window.AudioContext||window.webkitAudioContext)();if(actx.state=='suspended')actx.resume()}catch(e){}keepAwake()});
function alHtml(a,hist){return '<div class="al'+(a.acked?' ack':'')+(a.active?'':' off')+'"><div class=t><b>'+esc(a.type)+'</b> '+esc(a.text)+'<div class=mu>since '+clock(a.onAgoS)+' ('+ago(a.onAgoS)+' ago)'+(a.active?'':' · cleared '+clock(a.offAgoS))+(a.acked?' · acknowledged':'')+'</div></div>'+(a.active&&!a.acked?'<button data-a='+a.id+'>Ack</button>':'')+'</div>'}
function renderAlarms(){let act=(F.alarms||[]).filter(a=>a.active);$('alist').innerHTML=act.length?act.map(a=>alHtml(a)).join(''):'<div class=okc>No active alarm.</div>';
$('ahist').innerHTML=(F.alarmLog||[]).map(a=>alHtml(a,1)).join('')||'<div class=mu>none</div>'}
async function ack(id){sndStop();await post('/api/alarms/ack','id='+id);if(!wsOk)pollFleet()}
$('t-alarms').addEventListener('click',e=>{let b=e.target.closest('[data-a]');if(b)ack(+b.dataset.a)});
$('aack').onclick=$('back').onclick=()=>ack(0);$('bview').onclick=()=>go('alarms');
sndSet(sndOn());$('asnd').onchange=()=>sndSet($('asnd').checked);$('bmute').onclick=()=>sndSet(!sndOn());$('atest').onclick=()=>alert2(1);
// ---------- show ----------
function showTxt(s){if(!s)return '-';let t=s.st;if(s.firstLateUs!=null)t+=' · first cue '+(s.firstLateUs>=0?'+':'')+s.firstLateUs+' µs vs T';if(s.maxLateUs&&s.st!='not started')t+=' · max |late| '+s.maxLateUs+' µs';return t}
function renderShow(){let h='<table><tr><th>node</th><th>status</th><th>state</th><th>live</th><th>channels ok</th><th>last start</th></tr>';F.nodes.filter(x=>x.status!='removed').forEach(x=>{let s=x.show;h+='<tr><td>#'+x.num+' '+esc(x.name)+'</td><td>'+x.status+'</td><td>'+(x.state||'-')+'</td><td>'+esc((x.live||[]).join(', ')||'-')+'</td><td>'+(x.channels?x.channels.ok:'-')+'</td><td'+(s&&(s.st=='not started'||s.st=='stopped')?' class=err':'')+'>'+esc(showTxt(s))+'</td></tr>'});$('snodes').innerHTML=h+'</table>'}
$('sload').onclick=async()=>{let per={},err='';$('scues').value.split('\n').forEach((ln,i)=>{ln=ln.trim();if(!ln||ln[0]=='#')return;let p=ln.split(/[\s,;]+/),n=parseInt(p[0]),j=parseInt(String(p[1]).replace(/^J/i,'')),t=parseFloat(p[2]);
if(!(n>=1&&n<=99)||!(j>=1&&j<=24)||!(t>=0&&t<=3600)){err='line '+(i+1)+': "node jack seconds"';return}(per[n]=per[n]||[]).push(t+' '+j)});
if(err){$('smsg').textContent=err;return}let ks=Object.keys(per);if(!ks.length){$('smsg').textContent='no cues';return}
for(let n of ks){if(per[n].length>30){$('smsg').textContent='#'+n+': more than 30 cues';return}if(!nodeOf(n)||nodeOf(n).status!='present'){$('smsg').textContent='#'+n+' is not present';return}}
let ok=0;for(let n of ks){if(await cmd(+n,'seqload','&cues='+encodeURIComponent(per[n].join('\n'))))ok++}$('smsg').textContent='sent to '+ok+' of '+ks.length+' node(s): '+ks.map(n=>'#'+n+' '+per[n].length+' cue(s)').join(', ')+'. See the command results on the Fleet page.'};
$('sarm').onclick=$('farm').onclick;$('sgo').onclick=()=>{ask('Start the cue lists on every node? They start together 1.5 s after the master gets the command.','Start').then(k=>{if(k)cmd('all','seq start')})};$('sclr').onclick=()=>cmd('all','seq clear');$('sdis').onclick=()=>cmd('all','disarm');
// ---------- black box ----------
async function bbPage(n,from){for(let i=0;i<60;i++){let r=await jget('/api/bb?node='+n+'&from='+from);if(!r)return null;if(r.s==200)return r.j;if(r.s==202||r.s==409){await new Promise(z=>setTimeout(z,r.s==202?250:600));continue}return null}return null}
$('lget').onclick=async()=>{if(!F)return;let max=+$('lmax').value,ns=F.nodes.filter(x=>x.status=='present');LOG=[];$('llist').textContent='';
for(let x of ns){$('lmsg').textContent='node #'+x.num+'…';let p=await bbPage(x.num,4294967295);if(!p){LOG.push({node:x.num,k:'error',m:'no answer'});continue}
let from=Math.max(1,(p.last||0)-max+1),got=0,t0=Date.now();while(from&&got<max+50){p=await bbPage(x.num,from);if(!p)break;p.recs.forEach(r=>{r.node=x.num;LOG.push(r)});got+=p.recs.length;$('lmsg').textContent='node #'+x.num+': '+got+' record(s)';if(!p.next)break;from=p.next}
x._bb=got+' records in '+((Date.now()-t0)/1000).toFixed(1)+' s'}
$('lmsg').textContent='collected '+LOG.length+' record(s): '+ns.map(x=>'#'+x.num+' '+(x._bb||'-')).join(', ');let sel=$('lnode');sel.innerHTML='<option value=0>all nodes</option>'+ns.map(x=>'<option value='+x.num+'>#'+x.num+'</option>').join('');renderLog()};
function recText(r){switch(r.k){case 'event':return r.m;case 'pulse':return 'PULSE J'+r.ch+' '+r.res+' '+r.ms+' ms, VSYS '+r.vBefore+' → '+r.vMin+' V (sag '+r.sag+' V) '+r.src+' '+r.why;case 'stop':return 'STOP from '+r.who;
case 'cont':return 'continuity ('+r.when+'): '+r.ok+' ok / '+r.plugged+' plugged '+r.cls;case 'link':return 'links: master #'+r.master+(r.synced?'':' (not synced)')+', clock '+(r.residUs==null?'-':r.residUs+' µs')+', RTT '+r.rttUs+' µs, VSYS '+r.vRest+' V'+(r.temp!=null?', '+r.temp+' °C':'')+' · '+r.n.map(e=>'#'+e[0]+' in '+e[1]+'% out '+(e[2]==255?'?':e[2]+'%')+' '+e[3]+'dBm').join(', ');
case 'master':return 'MASTER #'+r.master+' (was #'+r.prev+', epoch '+r.epoch+'): '+r.why;case 'alarm':return (r.on?'ALARM ':'cleared ')+r.m;case 'boot':return 'BOOT ('+(RR[r.reason]||'reason '+r.reason)+'), slot '+r.slot+', build '+r.build+', boot '+r.boot+(r.recovered?', '+r.recovered+' records from RTC memory':'')+(r.dropped?', '+r.dropped+' dropped':'');case 'era':return 'fleet run '+r.era+' (fleet time restarts)';default:return r.m||JSON.stringify(r)}}
const RR=['unknown','power on','external pin','software restart','crash (panic)','interrupt watchdog','task watchdog','watchdog / planned restart','deep sleep','brown-out','SDIO','USB','JTAG','eFuse','power glitch','CPU lock-up'];
function kindOf(r){return r.k=='event'?r.c:r.k}
function sorted(){let L=LOG.slice();let era={};L.sort((a,b)=>a.node-b.node||a.s-b.s);let cur={};L.forEach(r=>{if(r.k=='era')cur[r.node]=r.era;r._era=cur[r.node]||''});
return L.sort((a,b)=>(a.f!=null&&b.f!=null&&a._era==b._era)?(a.f-b.f):(a.node-b.node||a.s-b.s))}
function renderLog(){let n=+$('lnode').value,c=$('lcat').value,L=sorted().filter(r=>(!n||r.node==n)&&(!c||kindOf(r)==c));
$('llist').textContent=L.slice(-1500).map(r=>(r.f!=null?('T+'+(r.f/1000).toFixed(3)).padStart(11):'(unsynced) ')+' #'+String(r.node).padEnd(3)+' '+String(kindOf(r)).padEnd(9)+recText(r)).join('\n')||'no records'}
$('lnode').onchange=$('lcat').onchange=renderLog;
function dl(name,txt,type){let a=document.createElement('a');a.href=URL.createObjectURL(new Blob([txt],{type:type}));a.download=name;document.body.appendChild(a);a.click();setTimeout(()=>{URL.revokeObjectURL(a.href);a.remove()},500)}
function stamp(){return new Date().toISOString().replace(/[:T]/g,'-').slice(0,19)}
$('ljson').onclick=()=>dl('blackbox-'+stamp()+'.json',JSON.stringify({fleet:F&&F.ssid,taken:new Date().toISOString(),records:sorted()},null,1),'application/json');
$('lcsv').onclick=()=>dl('blackbox-'+stamp()+'.csv','node,seq,uptime_ms,fleet_ms,era,kind,text\n'+sorted().map(r=>[r.node,r.s,r.u,r.f==null?'':r.f,r._era,kindOf(r),'"'+recText(r).replace(/"/g,'""')+'"'].join(',')).join('\n'),'text/csv');
// ---------- Fire page (this node): the channels as on the board, select, fire together or as a chain ----------
async function loadNode(){lastS=Date.now();nFullT=Date.now();let r=await jget('/api/status');if(!r||r.s!=200||r.j.error)return;S=r.j;if(S.csrf)csrf=S.csrf;renderNode(S)}
// 12i: with the live socket open the page asks every second for the compact status (/api/nstat, ~1.6 kB, over the socket)
// and fetches the full one (~9 kB) only on entering the tab, after an action, when the compact status' rev changes
// (settings, fault texts, self-test, battery, test results, a new event; at most every 2 s) and every 60 s; without a
// socket it polls /api/status every second as before
let nFullT=0,nBusy=false,nRev='';
const NK=['cls','v','r','fired','firedAgo','res','fms','ovr','elig'];
async function nodeTick(){if(nBusy)return;nBusy=true;try{let n=Date.now();
if(!S||!(ws&&wsOk&&ws.readyState==1)||n-nFullT>60000||(S.rev&&nRev&&nRev!==S.rev&&n-nFullT>2000)){nRev='';await loadNode();return}
lastS=n;let r=await jget('/api/nstat');if(!r||r.s!=200||!r.j.ch||r.j.error||!S)return;let c=r.j;
// a newer rev: keep the full status' static parts, take the live ones, fetch the full one at the next tick
if(c.rev!==S.rev)nRev=c.rev;
Object.keys(c).forEach(k=>{if(k!='ch'&&k!='rev')S[k]=c[k]});c.ch.forEach((a,i)=>{if(S.ch[i])NK.forEach((k,x)=>S.ch[i][k]=a[x])});renderNode(S)}finally{nBusy=false}}
// Board view from hw/openfireworks_v2.kicad_pcb, seen from the LED side (B.Cu faces up: the board is turned over about its
// N-S axis, enclosure/README.md, so KiCad x is mirrored): left column J24..J13 (KiCad x 198.5), right column J12..J1
// (x 98.5), rows y 61..149 mm at 8 mm from the top (switch / USB) down; each channel LED D1..D24 sits on the inner side
// of its jack (x 115 / 182); the heads D50 (x 156) and D49 (x 144) sit in the middle at y 79 = beside the third row.
const NROW=12,HEADROW=2,CLN={ok:'MATCH',open:'OPEN',short:'SHORT',noplug:'no plug',unknown:'not measured'};
let sel=[],pmode=0,pdel=1,pdu=1000,boardOk=false,actUp=-1,lastSt='',lastFa='',lastCd='',lastLd='',nOk=0;
function selLoad(){try{let o=JSON.parse(localStorage.getItem('ofw_sel')||'{}');sel=(o.sel||[]).filter((c,i,a)=>c>=0&&c<24&&a.indexOf(c)==i);pmode=o.m?1:0;if(o.d>=0)pdel=o.d;if(o.u==1||o.u==1000)pdu=o.u}catch(e){}}
function selSave(){try{localStorage.setItem('ofw_sel',JSON.stringify({sel:sel,m:pmode,d:pdel,u:pdu}))}catch(e){}}
function jk(i,side){return '<button class="jk '+side+'" data-c='+i+'><i class=led></i><span class=tx><b>J'+(i+1)+'</b><span class=cs></span><span class=lr></span></span><em class=ord></em></button>'}
function boardBuild(){let h='';for(let k=0;k<NROW;k++)h+=jk(23-k,'L')+(k==HEADROW?'<div class=hd><span class=hls><i class=hl data-h=1></i><i class=hl data-h=0></i></span><span>D50 D49</span></div>':'<div></div>')+jk(11-k,'R');$('board').innerHTML=h;boardOk=true}
// raw LED levels (0..255 before the current cap; 16 = a normal colour) -> screen colour: same hue, at least as bright as
// a normal LED colour, so a dim one (fired 8, not measured 4) stays dimmer than a normal one
function ledCss(h){if(!h||h.length<6)return '';let v=[0,2,4].map(i=>parseInt(h.substr(i,2),16)),m=Math.max(...v);if(!m||isNaN(m))return '';let k=255/Math.max(16,m);return 'rgb('+v.map(x=>Math.round(x*k)).join(',')+')'}
function resTxt(c){return c.res=='ok-bridge'?'bridge open':c.res=='ok'?'pulse ok':c.res=='aborted'?'ABORTED':c.res=='error'?'ERROR':c.res||''}
function fmtD(ms){return ms>=1000?+(ms/1000).toFixed(3)+' s':Math.round(ms)+' ms'}
function boardRender(s){if(!boardOk)boardBuild();let armed=s.state=='ARMED',L=s.led||'';
document.querySelectorAll('#board .hl').forEach(e=>{if(me)e.dataset.led=me});
s.ch.forEach((c,i)=>{let e=document.querySelector('#board [data-c="'+i+'"]');if(!e)return;let o=sel.indexOf(i),bad=c.res=='aborted'||c.res=='error';
e.className='jk '+(e.classList.contains('L')?'L':'R')+' s-'+c.cls+(o>=0?' sel':'');
let cs=e.querySelector('.cs'),lr=e.querySelector('.lr'),st,cc,sub='';
if(c.fired){st=bad?resTxt(c):'FIRED';cc=bad?'bad':'fired';sub=(bad?'':resTxt(c)+' · ')+(c.fms||0).toFixed(1)+' ms · '+ago(c.firedAgo/1000)}
else if(armed&&c.elig){st='WILL FIRE';cc='bad';sub=c.ovr?'override':CLN[c.cls]||''}
else{st=CLN[c.cls]||'?';cc=c.cls;sub=c.ovr?'override set':armed&&c.cls!='noplug'?'will not fire':c.cls=='open'?'no continuity':c.cls=='short'?'check plug / FET':''}
if(c.fault)sub='! '+c.fault;
cs.textContent=st;cs.className='cs '+cc;lr.textContent=sub;e.querySelector('.ord').textContent=o>=0?o+1:'';
let col=ledCss(L.substr(i*6,6)),d=e.querySelector('.led');if(col)d.style.setProperty('--lc',col);else d.style.removeProperty('--lc')})}
function planOf(){let d=Math.max(0,+pdel||0)*pdu;if(!isFinite(d))d=0;d=Math.round(d);let C=sel.map((c,i)=>[pmode?i*d:0,c]);
return {text:C.map(x=>(x[0]/1000).toFixed(3)+' '+(x[1]+1)).join('\n'),sig:sel.join(',')+'|'+(pmode&&sel.length>1?d:0),last:C.length?C[C.length-1][0]:0,d:d,n:C.length}}
function planName(p,a,m){a=a||sel;m=m==null?pmode:m;return a.map(c=>'J'+(c+1)).join(m&&p.d>0&&a.length>1?' → ':' + ')}
// the cue list this page loaded on the node (kept in the browser: the node only reports how many cues it holds)
function planRec(s){let r=null;try{r=JSON.parse(localStorage.getItem('ofw_plan')||'null')}catch(e){}if(!r||r.serial!=s.serial||s.uptime<r.up||s.seqN!=r.n)return null;return r}
function ready(s){return s.state=='SAFE'&&s.st.all=='pass'&&s.vrest>=4.6&&!s.armPending}
function stepsHtml(s){let ok=[],bad=[],n=s.ch.filter(c=>c.cls=='ok'&&!c.fired).length,vb=s.vrest,B=(t,k)=>'<button data-s='+k+'>'+t+'</button>';
let chk=(g,t,why,btn)=>g?ok.push('✓ '+t):bad.push('<li class=no><i>!</i><div class=t>'+why+'</div>'+(btn||'')+'</li>');
if(s.state=='FAULT')bad.push('<li class=no><i>!</i><div class=t><b>FAULT</b>: '+esc(s.fault)+' — switch SW1 off and on again</div></li>');
chk(vb>=4.6,'battery '+vb+' V',vb<2?'<b>No battery voltage</b>: SW1 on? Batteries in?':'<b>Battery too low to arm</b>: '+vb+' V at rest, needs 4.6 V',B('Test','bat'));
chk(s.st.all=='pass','self-test','<b>Self-test needed</b>: arming is refused until it passes'+(s.st.all=='FAIL'?' (it FAILED: see Self-test below)':''),B('Run','self'));
chk(n,n+' e-match'+(n>1?'es':''),'<b>No e-match</b> with continuity: plug one in (its LED turns green)',B('Check','scan'));
let stg=s.armPending?2:sel.length?1:0,F=['Tap jacks','ARM','press BOOT','hold FIRE'];if(!s.armBtn)F.splice(2,1);
return (ok.length?'<div class="okl mt">'+ok.join(' · ')+'</div>':'')+bad.join('')+'<div class="flow mt">'+F.map((t,i)=>'<span class="'+(i<stg?'d':i==stg?'c':'')+'">'+(i+1)+' '+t+'</span>').join('<b>›</b>')+'</div>'}
function fireRender(s){let p=planOf(),armed=s.state=='ARMED',lp=planRec(s),match=!!(lp&&lp.sig==p.sig&&sel.length),h='',st='',tl=armed?Math.max(0,s.armTimeoutS-Math.round(s.armedMs/1000)):0;
$('selt').textContent=sel.length?planName(p):'No channel selected';
$('mode').querySelectorAll('button').forEach(b=>b.classList.toggle('on',+b.dataset.m==pmode));$('dly').classList.toggle('hide',!pmode);
if(document.activeElement!=$('dv'))$('dv').value=pdel;$('du').value=pdu;
let t=!sel.length?'Tap jacks on the board: one, several together, or several as a chain with a delay.':sel.length==1?'One channel: fires when you hold FIRE.':
pmode&&p.d>0?sel.length+' channels, one every '+fmtD(p.d)+' in the order tapped (last at '+fmtD(p.last)+').':sel.length+' channels at once: one pulse at a time, about 25 ms apart.';
if(p.last/1000+5>s.armTimeoutS)t+=' Too long: the node disarms after '+Math.round(s.armTimeoutS/60)+' min armed.';$('plant').textContent=t;
if(s.state=='FAULT'||s.state=='BOOT')h='<div class=err>'+(s.state=='FAULT'?'FAULT — no firing until SW1 off/on':'starting…')+'</div>';
else if(s.seqRun){st='<div class=armst>FIRING: cue '+s.seqIdx+' / '+s.seqN+' · '+(s.seqT/1000).toFixed(1)+' s<div class=mu>STOP aborts the rest</div></div>'}
else if(s.armPending){st='<div class="armst pend">Press BOOT on the node now<div>'+Math.ceil(s.armPendingMs/1000)+' s left</div></div>'}
if(!armed&&!s.seqRun){let ld=s.seqN&&!s.armPending?'<div class="row mt"><span class="mu grow">'+(lp?'Plan loaded: '+esc(lp.name):'A cue list ('+s.seqN+' cues) is loaded on the node; ARM with a selection replaces it.')+'</span><button data-a=clr class=sm>Clear</button></div>':'';
if(ld!==lastLd){$('ldn').innerHTML=ld;lastLd=ld}}else if(lastLd){$('ldn').innerHTML='';lastLd=''}
if(!armed&&!s.seqRun&&!s.armPending&&s.state=='SAFE')h='<button class="armb bigb" data-a=arm'+(ready(s)?'':' disabled')+'>ARM'+(sel.length?' · '+(sel.length==1?'J'+(sel[0]+1):sel.length+' channels'):'')+'</button>';
if(armed&&!s.seqRun){st='<div class=arml><b>ARMED</b> · auto-disarm in '+Math.floor(tl/60)+':'+('0'+tl%60).slice(-2)+'</div>';
let el=c=>s.ch[c]&&s.ch[c].elig,no=sel.filter(c=>!el(c)).map(c=>'J'+(c+1));
if(match&&(sel.length>1||lp.n>1))h=(no.length==sel.length?'<div class=err>None of these will fire ('+no.join(', ')+').</div>':'<button class="firebtn bigb" data-a=seq><span>HOLD TO FIRE '+esc(planName(p))+'</span></button>'+(no.length?'<div class="err mt">will not fire: '+no.join(', ')+'</div>':''))+'<div class=mu>The node disarms when the plan is done.</div>';
else if(sel.length==1)h=el(sel[0])?'<button class="firebtn bigb" data-a=one><span>HOLD TO FIRE J'+(sel[0]+1)+'</span></button>':'<div class=err>J'+(sel[0]+1)+' will not fire ('+(s.ch[sel[0]].fired?'fired already':CLN[s.ch[sel[0]].cls])+').</div>';
else if(!sel.length)h='<div class=mu>Tap a jack that shows WILL FIRE, then hold FIRE.'+(lp?' Or take the plan loaded at arming:':'')+'</div>'+(lp?'<button data-a=pick class=mt>Select '+esc(lp.name)+'</button>':'');
else h='<div class=mu>Several channels fire only as the plan loaded when arming'+(lp?' ('+esc(lp.name)+')':' (none loaded)')+'. For this selection: disarm, then ARM again.</div><div class="acts mt"><button data-a=dis>Disarm</button>'+(lp?'<button data-a=pick>Select the plan</button>':'')+'</div>'}
if(st!==lastSt){$('fst').innerHTML=st;lastSt=st}
if(!holdEl&&h!==lastFa){$('fact').innerHTML=h;lastFa=h}
let e=s.ev&&s.ev[0];$('nmsg').textContent=e&&actUp>=0&&e.t>=actUp?'node: '+e.m:''}
function renderNode(s){let armed=s.state=='ARMED';nOk=Date.now();$('fact').classList.remove('hide');$('nhead').innerHTML='#'+s.nodeNum+' '+esc(s.name)+' <span class="badge '+s.state+'">'+(s.armPending?'ARM?':s.state)+'</span> <span class=mu>'+s.vsys+' V</span>';
$('fault').textContent=s.state=='FAULT'?'FAULT: '+s.fault+' — reset the node (SW1 off/on) to clear':'';
let sh=armed||s.seqRun?'':stepsHtml(s);if(sh!==lastCd){$('steps').innerHTML=sh;lastCd=sh}
$('nban').innerHTML=armed?'<div class=armst>ARMED — select below and hold FIRE. STOP disarms.</div>':'';
['scan','self','bat'].forEach(i=>$(i).disabled=s.state!='SAFE'||s.armPending);
boardRender(s);fireRender(s);
let g='<table><tr><th>jack</th><th>state</th><th>sense</th><th>last pulse</th><th>override</th></tr>';s.ch.forEach((c,i)=>{let r=c.cls=='ok'||c.cls=='short'?'&lt;0.5 kΩ':(c.r!=null&&c.r>=0?'~'+Math.round(c.r/1000)+' kΩ':'');
g+='<tr><td><b>J'+(i+1)+'</b></td><td class="cls c-'+c.cls+'">'+(CLN[c.cls]||'?')+(c.fault?'<div class=err>'+esc(c.fault)+'</div>':'')+'</td><td>'+(c.v!=null&&c.v>=0?c.v.toFixed(2)+' V ':'')+r+'</td><td>'+(c.fired?resTxt(c)+' '+(c.fms||0).toFixed(1)+' ms, '+ago(c.firedAgo/1000)+' ago':'-')+'</td><td>'+
(s.state=='SAFE'&&c.cls!='noplug'?'<label class="ov'+(c.ovr?' on':'')+'"><input type=checkbox data-o='+i+(c.ovr?' checked':'')+'>override</label>':c.ovr?'on':'-')+'</td></tr>'});g+='</table>';
if(g!==lastG&&!(document.activeElement&&document.activeElement.dataset&&document.activeElement.dataset.o!=null)){$('chd').innerHTML=g;lastG=g}
kv('dev',[['VSYS now / rest',s.vsys+' / '+s.vrest+' V'],['VFIRE',s.vfire+' V'],['V5_LED (estimate)',s.v5led+' V'],['Chip temp',s.temp==null?'-':s.temp+' °C'],['FW_ARM / FW_OE',s.fwArm+' / '+s.fwOe],['OE readback',s.oeRb],['BOOT confirm',s.armBtn?'needed for web arming':'OFF'],
['Pulse',s.pulse+' ms'],['WiFi clients',s.clients+(s.clients?' (weakest '+s.rssiMin+' dBm)':'')],['Uptime',ago(s.uptime/1000)],['Watchdog',s.wdt+' ms'],['Chain latched','0x'+s.latched],['Serial',esc(s.serial)],['Firmware',esc(s.fw+' '+s.variant+' '+s.build+' '+s.slot)]]);
kv('stk',Object.keys(s.st).filter(k=>k!='at').map(k=>[k,'<b class="'+s.st[k]+'">'+s.st[k]+'</b>']));let B=s.batt;kv('btk',[['result','<b class="'+B.ok+'">'+B.ok+'</b>'],['rest',B.rest+' V'],['under load',B.load+' V @ '+B.loadMa+' mA'],['R internal',B.r+' Ω'],['predicted fire current',B.ipred+' A (min 1.2)']]);
$('sq').textContent=s.seqRun?'running: cue '+s.seqIdx+'/'+s.seqN+' at '+(s.seqT/1000).toFixed(1)+' s':s.seqN?s.seqN+' cue(s) loaded':'no cues loaded';$('go').disabled=!armed||s.seqRun||!s.seqN;$('ld').disabled=armed||s.seqRun;
$('ev').textContent=s.ev.map(e=>'['+(e.t/1000).toFixed(1)+'] '+e.m).join('\n');if(document.activeElement!=$('pl'))$('pl').value=s.pulse;$('bth').classList.toggle('hide',!s.birthUnknown)}
function act(){actUp=S?S.uptime:-1;lastFa='';setTimeout(loadNode,400)}
function nRe(){if(S)renderNode(S)}
$('board').addEventListener('click',ev=>{let e=ev.target.closest('[data-c]');if(!e||!S)return;let i=+e.dataset.c,o=sel.indexOf(i);
if(o>=0)sel.splice(o,1);else{if(S.ch[i].cls=='noplug'&&!S.ch[i].ovr){toast('J'+(i+1)+': no plug');return}sel.push(i);buzz(15)}selSave();nRe()});
$('board').addEventListener('contextmenu',ev=>ev.preventDefault());
$('selclr').onclick=()=>{sel=[];selSave();nRe()};
$('selok').onclick=()=>{if(!S)return;let a=S.state=='ARMED';S.ch.forEach((c,i)=>{if((a?c.elig:c.cls=='ok'&&!c.fired)&&sel.indexOf(i)<0)sel.push(i)});selSave();nRe()};
$('mode').addEventListener('click',ev=>{let b=ev.target.closest('[data-m]');if(!b)return;pmode=+b.dataset.m;selSave();nRe()});
$('dv').oninput=()=>{let v=parseFloat($('dv').value);if(v>=0){pdel=v;selSave();nRe()}};$('du').onchange=()=>{pdu=+$('du').value;selSave();nRe()};
$('steps').addEventListener('click',ev=>{let b=ev.target.closest('[data-s]');if(b){post(b.dataset.s=='self'?'/api/selftest':'/api/scan');act()}});
async function armNow(){if(!S||!ready(S))return;keepAwake();let p=planOf(),nm=planName(p);
if(p.last/1000+5>S.armTimeoutS){toast('The chain is longer than the arm time ('+Math.round(S.armTimeoutS/60)+' min)');return}
if(!await ask('ARM node #'+S.nodeNum+'? '+(sel.length?'Plan: '+nm+(sel.length>1?(pmode&&p.d>0?', '+fmtD(p.d)+' apart':', together'):'')+'.':'No plan: you fire one channel at a time.')+(S.armBtn?' Then press BOOT on the node within 30 s.':''),'ARM'))return;
if(sel.length>1){let r=await post('/api/seq','cues='+encodeURIComponent(p.text));if(!r)return;let j={};try{j=await r.json()}catch(e){}
if(!j.ok){toast('plan refused: '+(j.error||r.status));return}
try{localStorage.setItem('ofw_plan',JSON.stringify({sig:p.sig,n:p.n,serial:S.serial,up:S.uptime,name:nm,sel:sel.slice(),m:pmode,d:pdel,u:pdu}))}catch(e){}}
await post('/api/arm');act()}
$('ldn').addEventListener('click',ev=>{let b=ev.target.closest('[data-a=clr]');if(b){post('/api/seqclear');try{localStorage.removeItem('ofw_plan')}catch(e){}act()}});
$('fact').addEventListener('click',ev=>{let b=ev.target.closest('[data-a]');if(!b||!S)return;let a=b.dataset.a;
if(a=='arm')armNow();else if(a=='clr'){post('/api/seqclear');try{localStorage.removeItem('ofw_plan')}catch(e){}act()}
else if(a=='dis'){cmd(me,'disarm');act()}else if(a=='pick'){let lp=planRec(S);if(lp){sel=lp.sel.slice();pmode=lp.m;pdel=lp.d;pdu=lp.u;selSave();nRe()}}});
$('fact').addEventListener('pointerdown',ev=>{let e=ev.target.closest('[data-a=seq],[data-a=one]');if(!e)return;ev.preventDefault();
holdStart(e,()=>{if(e.dataset.a=='seq')post('/api/seqstart').then(act);else if(sel.length==1)post('/api/fire','ch='+sel[0]).then(act)})});
$('fact').addEventListener('contextmenu',ev=>ev.preventDefault());
$('chd').addEventListener('change',ev=>{let e=ev.target;if(!e.dataset||e.dataset.o==null)return;let go=()=>post('/api/override','ch='+e.dataset.o+'&on='+(e.checked?1:0)).then(act);if(e.checked){ask('Override J'+(+e.dataset.o+1)+': fire it even without plug/continuity OK, or again after it fired?','Override').then(k=>{if(k)go();else e.checked=false});return}go()});
$('scan').onclick=()=>{post('/api/scan');act()};$('self').onclick=()=>{post('/api/selftest');act()};$('bat').onclick=()=>{post('/api/batt');act()};
$('ld').onclick=async()=>{let r=await post('/api/seq','cues='+encodeURIComponent($('cues').value));if(!r)return;let j=await r.json();try{localStorage.removeItem('ofw_plan')}catch(e){}$('sq').textContent=j.ok?j.n+' cue(s) loaded':'error: '+j.error};
$('go').onclick=()=>{ask('Start the sequence now?','Start').then(k=>{if(k)post('/api/seqstart').then(act)})};$('clr').onclick=()=>{post('/api/seqclear');act()};
selLoad();
// ---------- settings ----------
function renderSet(){let act=F.nodes.filter(x=>x.status!='removed'&&x.status!='never'),sel=$('rnum'),v=sel.value;
sel.innerHTML=act.filter(x=>x.num!=F.master).map(x=>'<option value='+x.num+'>#'+x.num+' '+esc(x.name)+'</option>').join('');if(v)sel.value=v;
renderHs();if(document.activeElement&&document.activeElement.closest('#names'))return;
$('names').innerHTML='<table>'+act.map(x=>'<tr><td>#'+x.num+'</td><td>'+esc(x.name)+'</td><td><input data-nm='+x.num+' maxlength=15 class=w150 placeholder="new name"></td><td><button data-nb='+x.num+'>Set</button></td></tr>').join('')+'</table>';otaTable()}
$('names').addEventListener('click',e=>{let b=e.target.closest('[data-nb]');if(!b)return;let i=document.querySelector('[data-nm="'+b.dataset.nb+'"]'),v=i.value.replace(/[^A-Za-z0-9_-]/g,'_');if(v)cmd(+b.dataset.nb,'name '+v)});
$('cref').onclick=async()=>{let r=await jget('/api/candidates');if(!r)return;let c=r.j.candidates||[];$('cands').innerHTML=c.length?'<table><tr><th>new node</th><th>signal</th><th>join code on its page</th><th></th></tr>'+c.map((x,i)=>'<tr><td>'+esc(x.name)+'<div class=mu>'+esc(x.serial)+'</div>'+(x.stale?'<div class=err>old key (it rebooted)</div>':'')+(x.conflict?'<div class=err>two keys heard</div>':'')+'</td><td>'+x.rssi+' dBm</td><td><input data-jc='+i+' placeholder="abcd-ef01" class=w150 autocapitalize=off></td><td><button data-jb='+i+'>Add</button></td></tr>').join('')+'</table>':'<div class=mu>No new node heard. Is it powered and unconfigured (setup WiFi visible)?</div>';$('cands')._c=c};
$('cands').addEventListener('click',async e=>{let b=e.target.closest('[data-jb]');if(!b)return;let x=$('cands')._c[+b.dataset.jb],code=document.querySelector('[data-jc="'+b.dataset.jb+'"]').value.trim().toLowerCase();
if(!/^[0-9a-f]{4}-[0-9a-f]{4}$/.test(code)){toast('type the join code shown on the new node (abcd-ef01)');return}
let r=await post('/api/join','serial='+encodeURIComponent(x.serial)+'&t='+Date.now()+'&code='+encodeURIComponent(code));if(!r)return;let j={};try{j=await r.json()}catch(z){}toast(r.status==202?'joining '+x.name+'…':'refused: '+(j.error||r.status))});
function rotBody(){let pw=$('rpw').value;if(!pw){$('rmsg').textContent='type the admin password to confirm';return null}
let c=new Uint8Array(16);crypto.getRandomValues(c);rotC=[...c].map(x=>x.toString(16).padStart(2,'0')).join('');
return 'pw='+encodeURIComponent(pw)+'&t='+Date.now()+'&claim='+rotC}
let rotC='',rotT=0,rotNp=false;
// "also change the admin password": remembered in this browser and asked for after the restart (new certificate)
function pwAfterCheck(){try{if(localStorage.getItem('ofwPwAfter')){toast('You asked to change the admin password: set it now (Settings).');go('set');let o=$('op');o&&o.focus()}}catch(e){}}
async function rotStart(u,b,what,acc){$('rmsg').textContent=what+'…';let r=await post(u,b);$('rpw').value='';if(!r)return;let j={};try{j=await r.json()}catch(z){}
if(r.status!=202){$('rmsg').textContent='refused: '+(j.error||r.status);return}rotNp=$('rnpc').checked;try{if(rotNp)localStorage.setItem('ofwPwAfter','1')}catch(e){}
if(!acc){$('rmsg').textContent=what+' started: everyone signs in again.';rotC='';return}
$('rmsg').textContent=what+' started: waiting for the new WiFi password…';rotT=Date.now();rotPoll()}
async function rotPoll(){if(!rotC||Date.now()-rotT>90000){if(rotC)$('rmsg').textContent='no new WiFi password received (the node did not get the new key: see Alarms; USB "wifi" prints it)';return}
let r=null,j=null;try{r=await fetch('/api/rotation',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'claim='+rotC});j=await r.json()}catch(e){}
if(j&&j.ready){rotShow(j);return}setTimeout(rotPoll,700)}
function rotShow(j){$('rot').classList.remove('hide');kv('rotkv',[['WiFi',esc(j.ssid)],['Password','<b>'+esc(j.pass)+'</b>']]);try{draw(j.qr,'rqr')}catch(x){$('rqr').classList.add('hide')}
let s=j.restartInMs>0?Math.round(j.restartInMs/1000):0;
$('rotmsg').innerHTML=(s?'The nodes restart their WiFi in about '+s+' s. ':'The nodes restart their WiFi now. ')+'Then this phone / PC loses the connection once:<br>1. Join <b>'+esc(j.ssid)+'</b> again with the new password (scan the QR code with another phone, or type it; the old password no longer works).<br>2. Open <b>https://192.168.4.1/</b> and accept the <b>new certificate</b> once (the old one is no longer used).<br>3. Sign in again (same admin password)'+(rotNp?', then set the <b>new admin password</b> (this page asks for it).':'.')+'<br>4. On this phone / PC: forget the old saved WiFi password and remove an exception you added for the old certificate; never accept a certificate warning for the old one again.<br>Write the WiFi password down now: it is shown only here (and by USB <code>wifi</code> on a node).';
$('rmsg').textContent='rotation done on this node';rotC='';window.scrollTo(0,0)}
$('rotx').onclick=()=>$('rot').classList.add('hide');
$('rgo').onclick=async()=>{let n=$('rnum').value;if(!n)return;let b=rotBody();if(!b)return;if(!await ask('Remove node #'+n+'? It forgets the fleet (factory reset). The fleet key, WiFi password and certificate change: every phone / PC reconnects once.'))return;rotStart('/api/remove','num='+n+'&'+b,'removing #'+n,1)};
$('rk').onclick=async()=>{let a=$('rka').checked,b=rotBody();if(!b)return;if(!await ask(a?'Rotate the fleet key, WiFi password and certificate now? Every phone / PC reconnects once and signs in again.':'Rotate the fleet key now? Everyone signs in again.'))return;rotStart('/api/rekey',b+(a?'&access=1':''),'key rotation',a)};
$('pwc').onclick=async()=>{let r=await post('/api/passwd','old='+encodeURIComponent($('op').value)+'&new='+encodeURIComponent($('np').value));$('pwm').textContent=r&&r.ok?'changed':'failed';$('op').value=$('np').value='';if(r&&r.ok)try{localStorage.removeItem('ofwPwAfter')}catch(e){}};
$('pls').onclick=()=>post('/api/pulse','ms10='+Math.round(parseFloat($('pl').value)*10));$('bth').onclick=()=>post('/api/birthtime','epochMs='+Date.now());
$('lo').onclick=async()=>{await post('/api/logout');wsClose();show(0)};
function upload(target,via){let f=$('ofile').files[0]||otaFile;if(!f){toast('choose the .ota.bin first');return}otaFile=f;let x=new XMLHttpRequest();x.open('POST','/api/ota');x.setRequestHeader('X-CSRF-Token',csrf);x.setRequestHeader('X-Fleet','1');
if(target)x.setRequestHeader('X-Fleet-Target',target);if(via)x.setRequestHeader('X-Fleet-Via',via);x.setRequestHeader('Content-Type','application/octet-stream');
x.upload.onprogress=e=>{if(e.lengthComputable){$('oprog').style.width=(e.loaded/e.total*100).toFixed(0)+'%';$('omsg').textContent='upload '+(e.loaded/e.total*100).toFixed(0)+'% (then this node checks the signature)'}};
x.onload=()=>{let j={};try{j=JSON.parse(x.responseText)}catch(e){}$('omsg').textContent=x.status==202?'signature ok: '+(target?'sending to #'+target+(via?' via #'+via:''):'sending to the fleet')+'…':'refused: '+(j.error||x.status);if(x.status==202){otaPoll=Date.now()+600000;otaStatus()}};
x.onerror=()=>$('omsg').textContent='upload failed (connection)';x.send(f)}
$('oall').onclick=()=>{ask('Update the whole fleet with '+(($('ofile').files[0]||{}).name||'?')+'?','Update').then(k=>{if(k)upload(0,0)})};
async function otaStatus(){if(Date.now()>otaPoll)return;let r=await jget('/api/ota/status');if(r&&r.j.ota){let o=r.j.ota.origin,h='<table><tr><th>node</th><th>state</th><th>chunks</th><th>error</th></tr>';
(o.peers||[]).forEach(p=>{h+='<tr><td>#'+p.num+'</td><td>'+esc(p.state)+'</td><td>'+p.have+' / '+o.chunks+'</td><td>'+esc(p.err||(p.ageMs>20000?'silent':''))+'</td></tr>'});$('otab').innerHTML=h+'</table>';
$('omsg').textContent=o.phase+': '+o.msg+' ('+Math.round((o.elapsedMs||0)/1000)+' s, '+o.framesSent+' frames, round '+o.round+')';let have=(o.peers||[]).reduce((a,p)=>a+Math.min(p.have,o.chunks),0),all=(o.peers||[]).length*o.chunks;if(all)$('oprog').style.width=(have/all*100).toFixed(0)+'%';
if(o.phase=='done'||o.phase=='failed'){otaPoll=0;return}}setTimeout(otaStatus,2000)}
function otaTable(){if(otaPoll)return;let b=F.build,bad=F.nodes.filter(x=>x.status=='present'&&x.build&&x.buildMismatch),L=F.otaLast,
lf=L&&L.committed?(L.failed||[]).filter(f=>{let x=nodeOf(f.num);return !bad.some(y=>y.num==f.num)&&!(x&&x.status=='present'&&x.build&&b.startsWith(x.build))&&!(x&&x.status=='removed')}):[];
if(!bad.length&&!lf.length){if(!$('otab').dataset.keep)$('otab').innerHTML='<div class=mu>All present nodes run build '+esc(b)+'.</div>';return}
let rows=bad.map(x=>{let l=x.link||{},via=l.hops>1?l.via:0;return '<tr><td>#'+x.num+'</td><td>'+esc(x.build)+'</td><td><button data-ot='+x.num+' data-ov='+via+'>'+(via?'Update via #'+via:'Update this node')+'</button></td></tr>'});
lf.forEach(f=>{let x=nodeOf(f.num);rows.push('<tr><td>#'+f.num+'</td><td class=err>not updated: '+esc(f.why)+(f.err?' ('+esc(f.err)+')':'')+', '+f.have+' / '+L.chunks+' chunks'+(x&&x.status!='present'?' · '+esc(x.status):'')+'</td><td><button data-ot='+f.num+' data-ov=0>Update this node</button></td></tr>')});
$('otab').innerHTML='<table><tr><th>node</th><th>build / last fleet update</th><th>repair</th></tr>'+rows.join('')+'</table><div class=mu>Left out by the fleet update (weak link to the origin, or not present). Sends the chosen file again to that node only'+(bad.some(x=>(x.link||{}).hops>1)?', through the node it is routed by':'')+'.</div>'}
$('otab').addEventListener('click',e=>{let b=e.target.closest('[data-ot]');if(!b)return;let t=+b.dataset.ot,v=+b.dataset.ov;ask('Update #'+t+(v?' via #'+v:'')+' with '+((($('ofile').files[0]||otaFile)||{}).name||'?')+'?','Update').then(k=>{if(k)upload(t,v)})});
// ---------- radio channel + hotspot (phase 6b) ----------
function dbm(v){return v==null||v<=-128?'none':v+' dBm'}
function hsText(h){if(!h||!h.set)return 'none';let t=esc(h.ssid)+': '+esc(h.state);if(h.ip)t+=' — <a class=lnk href="https://'+esc(h.ip)+'/">https://'+esc(h.ip)+'/</a> (channel '+h.ch+', '+h.rssi+' dBm)';if(h.byMaster)t+=' · master #'+h.byMaster;return t}
function renderRadio(){let r=F.radio;if(!r){$('mrad').innerHTML='<div class=mu>not reported by this node</div>';$('mscan').innerHTML='';return}let e=r.eval||{},ch=e.chans||[],sr=r.search||{};
let res=e.resCode?esc(e.res)+(e.trigger?' (after: '+esc(e.trigger)+')':'')+(e.wCur>-128?'; worst node on the channel then in use '+dbm(e.wCur)+(e.wNew>-128?', on the best one '+dbm(e.wNew):''):'')+(e.ageS>=0?', '+ago(e.ageS)+' ago':''):'none yet';
kv('mrad',[['Channel','<b>'+r.ch+'</b>'+(r.next?' → <b>'+r.next+'</b> in '+((r.inMs||0)/1000).toFixed(1)+' s ('+esc(r.nextWhy)+')':'')],['Why',esc(r.why)+(r.lastSwitchAgoS!=null?' ('+ago(r.lastSwitchAgoS)+' ago)':'')],['Last evaluation',res],
['Rule','switch only if a channel is ≥ '+e.margin+' dB quieter for the worst node and the current one is louder than '+e.quiet+' dBm; never while live'],['Switches since boot',r.switches],
['Fleet search',(sr.runs||0)+' scan(s), '+(sr.moves||0)+' move(s)'+(sr.foundCh?'; last: '+sr.foundN+' fleet AP(s) on channel '+sr.foundCh:'')],['Hotspot',hsText(r.hs)]]);
let sc=r.scan||[],cols=ch.map((c,i)=>[c,i]).filter(x=>x[0]);if(!sc.length){$('mscan').innerHTML='<div class=mu>No scan table yet.</div>';return}
let h='<table><tr><th>node</th><th>mesh delivery</th>'+cols.map(x=>'<th>ch '+x[0]+(x[0]==r.ch?' (in use)':'')+'</th>').join('')+'</tr>';
sc.forEach(v=>{h+='<tr><td>#'+v[0]+'</td><td class="q-'+qc(v[1]/100)+'">'+v[1]+' %</td>'+cols.map(x=>'<td>'+v[2+2*x[1]]+' AP · '+dbm(v[3+2*x[1]])+'</td>').join('')+'</tr>'});
h+='<tr><th>worst node</th><th></th>'+cols.map(x=>'<th>'+dbm(Math.max(...sc.map(v=>v[3+2*x[1]])))+'</th>').join('')+'</tr>';
$('mscan').innerHTML=h+'</table><div class=mu>Foreign WiFi each node heard on 1 / 6 / 11 (and the channel in use): number of networks and their summed power (overlapping channels weighted). The fleet takes the channel whose worst node hears the least.</div>'}
function hsStored(){try{return localStorage.getItem('ofwHsIp')||''}catch(e){return ''}}
function hsSave(){let h=F&&F.radio&&F.radio.hs;if(h&&h.ip)try{localStorage.setItem('ofwHsIp',h.ip)}catch(e){}}
function renderHs(){let h=(F.radio||{}).hs||{},ip=hsStored();kv('hsk',[['Hotspot',h.set?esc(h.ssid):'none'],['State',h.set?esc(h.state)+(h.byMaster?' (master #'+h.byMaster+')':''):'-'],
['Address',h.ip?'<a class=lnk href="https://'+esc(h.ip)+'/">https://'+esc(h.ip)+'/</a>':'-'],['Name on the hotspot','<a class=lnk href="https://nodes.local/">https://nodes.local/</a>'],
['Saved in this browser',ip?'<a class=lnk href="https://'+esc(ip)+'/">https://'+esc(ip)+'/</a>':'-'],['Fleet channel',F.radio?F.radio.ch:'-']])}
function loginHs(){let ip=hsStored(),e=$('lhs');if(ip&&location.hostname!=ip){e.innerHTML='On the phone hotspot: <a class=lnk href="https://'+esc(ip)+'/">https://'+esc(ip)+'/</a> or <a class=lnk href="https://nodes.local/">https://nodes.local/</a>';e.classList.remove('hide')}else e.classList.add('hide')}
$('chev').onclick=async()=>{$('chmsg').textContent='asking the master…';let r=await post('/api/channel','');if(!r)return;let j={};try{j=await r.json()}catch(e){}$('chmsg').textContent=r.status==202?'evaluation started: every node scans for ~3 s (the mesh keeps running)':'refused: '+(j.error||r.status)};
$('chgo').onclick=async()=>{let c=$('chsel').value;if(!await ask('Move the whole fleet to channel '+c+'? Every node switches in 3 s; phones / PCs reconnect once.'))return;let r=await post('/api/channel','ch='+c);if(!r)return;let j={};try{j=await r.json()}catch(e){}$('chmsg').textContent=r.status==202?'requested: the master announces the switch (not while live, not while the hotspot holds the channel)':'refused: '+(j.error||r.status)};
$('hsset').onclick=async()=>{let ss=$('hss').value,pw=$('hsp').value;if(!ss||ss.length>32){$('hsm').textContent='name: 1 to 32 characters';return}if(pw&&(pw.length<8||pw.length>63)){$('hsm').textContent='password: empty (open network) or 8 to 63 characters';return}
let r=await post('/api/hotspot','ssid='+encodeURIComponent(ss)+'&pass='+encodeURIComponent(pw));$('hsp').value='';if(!r)return;let j={};try{j=await r.json()}catch(e){}$('hsm').textContent=r.ok?'saved: the master looks for it':'refused: '+(j.error||r.status);if(r.ok)$('hss').value=''};
$('hsclr').onclick=async()=>{if(!await ask('Clear the hotspot? The master leaves it; the fleet stays on its channel.'))return;let r=await post('/api/hotspot','clear=1');if(!r)return;$('hsm').textContent=r.ok?'cleared':'refused';try{localStorage.removeItem('ofwHsIp')}catch(e){}};
// ---------- navigation, STOP, login, theme ----------
function go(t){tab=t;document.querySelectorAll('#tabs button').forEach(b=>b.classList.toggle('on',b.dataset.t==t));document.querySelectorAll('main section').forEach(s=>s.classList.toggle('hide',s.id!='t-'+t));
try{localStorage.setItem('ofw_tab2',t)}catch(e){}if(F)onFleet(F);if(t=='node')loadNode();window.scrollTo(0,0)}
$('tabs').addEventListener('click',e=>{let b=e.target.closest('[data-t]');if(b)go(b.dataset.t)});
function stop(){if(Date.now()-stopT<400)return;stopT=Date.now();buzz([120,60,120]);holdEnd();if(ws&&ws.readyState==1)try{ws.send('s')}catch(e){}fetch('/api/stop',{method:'POST'}).then(()=>toast('STOP sent to every node'),()=>toast(ws?'STOP sent over the live link':'STOP: no connection!'))}
$('stop').addEventListener('pointerdown',ev=>{ev.preventDefault();stop()});$('stop').onclick=stop;
function theme(t){document.body.classList.toggle('sun',t=='sun');$('sun').textContent=t=='sun'?'Night':'Sun';try{localStorage.setItem('ofw_theme',t)}catch(e){}}
$('sun').onclick=()=>theme(document.body.classList.contains('sun')?'night':'sun');try{theme(localStorage.getItem('ofw_theme')||'night')}catch(e){theme('night')}
$('lb').onclick=async()=>{let r;try{r=await fetch('/api/login',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'password='+encodeURIComponent($('pw').value)})}catch(e){$('le').textContent='no connection';return}$('pw').value='';
if(r.ok){$('le').textContent='';start()}else $('le').textContent=r.status==429?'Too many attempts - wait':r.status==503?'The fleet clock is not ready yet - try again in a few seconds':'Wrong password'};
$('pw').onkeydown=e=>{if(e.key=='Enter')$('lb').onclick()};
document.addEventListener('visibilitychange',()=>{if(document.visibilityState=='visible'){keepAwake();if(!ws)wsOpen()}else holdEnd()});
(async()=>{let r=await jget('/api/session');if(r&&r.s==200){csrf=r.j.csrf;me=r.j.self;show(1);wsOpen();pollFleet();setTimeout(pwAfterCheck,500)}else if(r&&r.s==401&&await autoLogin())start();else{show(0);loginHs()}let t='node';try{t=localStorage.getItem('ofw_tab2')||t}catch(e){}go($('t-'+t)?t:'node')})();
</script></body></html>)HTML";

// Setup page (unconfigured node only). %N% = CSP nonce, %D% = node name. The QR encoder below is
// self-contained (byte mode, ECC M, versions 1-6; checked against zbar) so the page needs nothing external.
static const char SETUP_HTML[] = R"HTML(<!doctype html><html lang=en><head><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1,viewport-fit=cover"><meta name=color-scheme content="dark light">
<title>Set up %D%</title>
<style nonce="%N%">
)HTML" WEBUI_CSS_COMMON R"HTML(main{padding:10px;max-width:560px;margin:auto}.card{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:12px;margin-bottom:10px}
h2{font-size:15px;margin:0 0 8px;color:var(--mu);text-transform:uppercase;letter-spacing:.05em}
input{font:inherit;font-size:17px;background:var(--bg);color:var(--tx);border:2px solid var(--line);border-radius:10px;padding:10px;min-height:52px;width:100%;margin-bottom:8px}
.save{width:100%;min-height:60px;font-size:20px;font-weight:800;background:#1f3d2a;border-color:var(--ok)}
.row{display:flex;gap:8px;align-items:center}.row input{margin:0}.hide{display:none}.err{color:var(--bad);font-weight:700}
.mt{margin-top:8px}.big{font-size:22px;font-weight:800;word-break:break-all}.ok{color:var(--ok);font-weight:800}
canvas{display:block;margin:10px auto;background:#fff;border-radius:8px;max-width:100%}
</style></head><body>
<header><div class=t><b>Set up %D%</b> <span class="badge BOOT">NEW</span><div class=mu>First start: admin password (optional) and hotspot</div></div>
<button class=sunb id=sun>Sun</button></header>
<main>
<div id=form>
<div class=card><h2>Admin password</h2>
<input id=p1 type=password autocomplete=new-password placeholder="Password (empty = no sign-in)">
<input id=p2 type=password autocomplete=new-password placeholder="Repeat the password">
<div class=mu>Optional: leave both fields empty and the web UI needs no sign-in (anyone on the WiFi can then arm and fire). One password for this node and later for all nodes of the fleet; only a salted hash is stored.</div></div>
<div class=card><h2>Phone hotspot (optional)</h2>
<input id=hs autocomplete=off autocapitalize=off spellcheck=false maxlength=32 placeholder="Hotspot name (SSID)">
<input id=hp type=password autocomplete=off maxlength=63 placeholder="Hotspot password">
<div class=mu>Stored now; a later firmware lets the node join your phone's hotspot so the phone keeps its internet.</div></div>
<button class=save id=save>Save</button><div class="err mt" id=er></div>
<div class="mu mt">Until this is saved, anyone near the node can set it up.</div>
<div class="card mt"><h2>Or add it to an existing fleet</h2>
<div class=mu>Do not save here. Open the fleet UI on a node of the fleet: it lists this node as a new device with the join code <b>%K%</b>. Add it there only if the codes match.</div></div>
</div>
<div id=done class=hide>
<div class=card><h2>Done</h2><div class=ok>The node is set up.</div>
<div class=mt>It restarts its WiFi in a few seconds. Then join this network:</div>
<div class="mu mt">WiFi name</div><div class=big id=ws></div>
<div class="mu mt">WiFi password</div><div class=row><input id=wp readonly><button id=cp>Copy</button></div>
<canvas id=qr width=10 height=10></canvas>
<div class=mu>Other phones and tablets: scan this code with the camera to join.</div>
<div class=mt>After joining, open <b>https://192.168.4.1/</b> (sign in with your admin password, if you set one).</div>
<div class="mu mt" id=cd></div></div>
</div>
</main>
<script nonce="%N%">
const $=i=>document.getElementById(i);
function qrEnc(s){
const EC=[0,10,16,26,18,24,16],NB=[0,1,1,1,2,2,4];
let d=[...new TextEncoder().encode(s)],v=1,dc,raw;
const rawM=v=>{let r=(16*v+128)*v+64;if(v>=2){let a=(v/7|0)+2;r-=(25*a-10)*a-55}return r};
for(;;v++){if(v>6)throw Error('qr: text too long');raw=rawM(v)>>3;dc=raw-EC[v]*NB[v];if(d.length+2<=dc)break}
let bits=[];const put=(x,n)=>{for(let i=n-1;i>=0;i--)bits.push(x>>>i&1)};
put(4,4);put(d.length,8);d.forEach(b=>put(b,8));put(0,Math.min(4,dc*8-bits.length));put(0,(8-bits.length%8)%8);
for(let p=0xEC;bits.length<dc*8;p^=0xEC^0x11)put(p,8);
let dat=[];for(let i=0;i<bits.length;i+=8){let b=0;for(let j=0;j<8;j++)b=b<<1|bits[i+j];dat.push(b)}
const mul=(x,y)=>{let z=0;for(let i=7;i>=0;i--){z=(z<<1)^((z>>>7)*0x11D);z^=(y>>>i&1)*x}return z};
let e=EC[v],dv=new Array(e).fill(0);dv[e-1]=1;for(let i=0,r=1;i<e;i++){for(let j=0;j<e;j++){dv[j]=mul(dv[j],r);if(j+1<e)dv[j]^=dv[j+1]}r=mul(r,2)}
const rem=a=>{let r=new Array(e).fill(0);a.forEach(b=>{let f=b^r.shift();r.push(0);dv.forEach((c,i)=>r[i]^=mul(c,f))});return r};
let nb=NB[v],ns=nb-raw%nb,sl=(raw/nb)|0,blk=[],k=0;
for(let i=0;i<nb;i++){let b=dat.slice(k,k+sl-e+(i<ns?0:1));k+=b.length;let c=rem(b);if(i<ns)b.push(0);blk.push(b.concat(c))}
let cw=[];for(let i=0;i<blk[0].length;i++)blk.forEach((b,j)=>{if(i!=sl-e||j>=ns)cw.push(b[i])});
let n=v*4+17,M=new Uint8Array(n*n),F=new Uint8Array(n*n);
const set=(x,y,b)=>{M[y*n+x]=b?1:0;F[y*n+x]=1};
for(let i=0;i<n;i++){set(6,i,i%2==0);set(i,6,i%2==0)}
[[3,3],[n-4,3],[3,n-4]].forEach(([x,y])=>{for(let dy=-4;dy<=4;dy++)for(let dx=-4;dx<=4;dx++){let X=x+dx,Y=y+dy,q=Math.max(Math.abs(dx),Math.abs(dy));if(X>=0&&X<n&&Y>=0&&Y<n)set(X,Y,q!=2&&q!=4)}});
if(v>1)for(let dy=-2;dy<=2;dy++)for(let dx=-2;dx<=2;dx++)set(n-7+dx,n-7+dy,Math.max(Math.abs(dx),Math.abs(dy))!=1);
const fmt=mk=>{let r=mk;for(let i=0;i<10;i++)r=(r<<1)^((r>>>9)*0x537);let b=(mk<<10|r)^0x5412,g=i=>b>>>i&1;
for(let i=0;i<6;i++)set(8,i,g(i));set(8,7,g(6));set(8,8,g(7));set(7,8,g(8));for(let i=9;i<15;i++)set(14-i,8,g(i));
for(let i=0;i<8;i++)set(n-1-i,8,g(i));for(let i=8;i<15;i++)set(8,n-15+i,g(i));set(8,n-8,1)};
fmt(0);
let i=0;for(let r=n-1;r>=1;r-=2){if(r==6)r=5;for(let vt=0;vt<n;vt++)for(let j=0;j<2;j++){let x=r-j,y=((r+1)&2)==0?n-1-vt:vt;
if(!F[y*n+x]&&i<cw.length*8){M[y*n+x]=cw[i>>>3]>>>(7-(i&7))&1;i++}}}
const MF=[(x,y)=>(x+y)%2==0,(x,y)=>y%2==0,(x,y)=>x%3==0,(x,y)=>(x+y)%3==0,(x,y)=>((x/3|0)+(y/2|0))%2==0,
(x,y)=>x*y%2+x*y%3==0,(x,y)=>(x*y%2+x*y%3)%2==0,(x,y)=>((x+y)%2+x*y%3)%2==0];
const app=mk=>{for(let y=0;y<n;y++)for(let x=0;x<n;x++)if(!F[y*n+x]&&MF[mk](x,y))M[y*n+x]^=1};
const pen=()=>{let p=0,dk=0;const at=(x,y,t)=>t?M[x*n+y]:M[y*n+x];
for(let t=0;t<2;t++)for(let y=0;y<n;y++){let run=1,w='';for(let x=0;x<n;x++){let c=at(x,y,t);w+=c;if(x&&c==at(x-1,y,t)){run++;if(run==5)p+=3;else if(run>5)p++}else run=1}
for(let q=w.indexOf('1011101');q>=0;q=w.indexOf('1011101',q+1)){if(w.substr(q-4,4)=='0000'||w.substr(q+7,4)=='0000'||q<4||q+11>n)p+=40}}
for(let y=0;y<n-1;y++)for(let x=0;x<n-1;x++){let c=M[y*n+x];if(c==M[y*n+x+1]&&c==M[(y+1)*n+x]&&c==M[(y+1)*n+x+1])p+=3}
M.forEach(c=>dk+=c);return p+10*(Math.abs(dk*20-n*n*10)/(n*n)|0)};
let best=0,bp=1e9;for(let mk=0;mk<8;mk++){app(mk);fmt(mk);let p=pen();if(p<bp){bp=p;best=mk}app(mk)}
app(best);fmt(best);return{n,m:M}}

function draw(t){let q=qrEnc(t),c=$('qr'),s=Math.max(4,Math.floor(260/(q.n+8))),z=(q.n+8)*s,g;c.width=c.height=z;g=c.getContext('2d');
g.fillStyle='#fff';g.fillRect(0,0,z,z);g.fillStyle='#000';for(let y=0;y<q.n;y++)for(let x=0;x<q.n;x++)if(q.m[y*q.n+x])g.fillRect((x+4)*s,(y+4)*s,s,s)}
function theme(t){document.body.classList.toggle('sun',t=='sun');$('sun').textContent=t=='sun'?'Night':'Sun';try{localStorage.setItem('ofw_theme',t)}catch(e){}}
$('sun').onclick=()=>theme(document.body.classList.contains('sun')?'night':'sun');
try{theme(localStorage.getItem('ofw_theme')||'night')}catch(e){theme('night')}
$('save').onclick=async()=>{let a=$('p1').value,b=$('p2').value,e=$('er');e.textContent='';
if(a!==b){e.textContent='The two passwords differ.';return}
if($('hp').value&&!$('hs').value){e.textContent='Hotspot password without a hotspot name.';return}
if($('hp').value&&$('hp').value.length<8){e.textContent='A hotspot password has at least 8 characters.';return}
$('save').disabled=true;let r,j={};
try{r=await fetch('/api/setup',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded','X-Setup':'1'},
body:'password='+encodeURIComponent(a)+'&password2='+encodeURIComponent(b)+'&hsSsid='+encodeURIComponent($('hs').value)+'&hsPass='+encodeURIComponent($('hp').value)});j=await r.json()}catch(x){}
$('p1').value=$('p2').value=$('hp').value='';
if(!r||!r.ok||!j.ok){$('save').disabled=false;e.textContent=j.error=='configured'?'This node is already set up.':'Not saved ('+(j.error||'no answer')+'). Try again.';return}
$('form').className='hide';$('done').className='';$('ws').textContent=j.ssid;$('wp').value=j.pass;try{draw(j.qr)}catch(x){$('qr').className='hide'}
let n=j.restartS||3,t=setInterval(()=>{n--;$('cd').textContent=n>0?'WiFi restart in '+n+' s':'The setup network is gone now: join '+j.ssid+'.';if(n<=0)clearInterval(t)},1000)};
$('cp').onclick=async()=>{let w=$('wp');try{await navigator.clipboard.writeText(w.value);$('cp').textContent='Copied'}catch(x){w.select();try{document.execCommand('copy');$('cp').textContent='Copied'}catch(y){}}};
</script></body></html>)HTML";

// Plain-HTTP captive-portal page (setup mode only, every path on port 80). Carries no data.
static const char CAPTIVE_HTML[] = R"HTML(<!doctype html><html lang=en><head><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1"><title>Node setup</title></head>
<body><h1>Node setup</h1><p><a href="https://192.168.4.1/"><big><b>Tap here to continue</b></big></a></p>
<p>If nothing opens: open a browser and go to https://192.168.4.1/ (accept the device certificate).</p></body></html>)HTML";
