// The phone dashboard page (served at /, see phone.cpp): one self-contained file, no outside scripts or fonts.
//
// Pages of widgets, swiped left and right (CSS scroll-snap), dots and arrows below. The layout is the phone's choice:
// Edit mode (the pencil) adds, removes, reorders (drag) and resizes widgets (S, M, L, W: a full-width strip) and adds,
// removes and reorders pages. Portrait and landscape have a layout each; Orientation picks Auto, Portrait or Landscape.
// Layouts are saved on the PC (/layout.json, phone-layout.json next to GT6.exe), with localStorage as a cache.
// The default layout follows the in-game MFD's pages (core/hud.cpp PAGES) after a driving page: Fuel (with the fuel
// map), TCS, ABS, ASM, Brake F, Brake R, Centre diff, Laps, Tyres. Controls send {"cmd":"step","item":..,"delta":..}.
// Test aids in the address: ?page=n, ?edit=1, ?orient=portrait|landscape (without saving), ?fake=1 (sample data).
// ?preview=1: sample data, but the layout is still loaded and saved. ?studio=1 (with preview): inside the launcher's
// layout editor (HUD > Phone, launcher/phone_studio.inc), which drives it through window.gt6 and hides the edit bar.
// Background: the layout's bg, 'grey' (default) or 'oled' (pure black, for OLED phones).
// The screen stays on while the page is open: the Screen Wake Lock where the browser allows it (only on https or on
// this PC), otherwise a silent, nearly invisible looping video, which phones also keep the screen on for.
namespace {
const char kPage[] = R"HTML(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="theme-color" content="#0b0d10"><meta name="apple-mobile-web-app-capable" content="yes"><meta name="mobile-web-app-capable" content="yes">
<title>GT6 dashboard</title><style>
:root{--bg:#0b0d10;--panel:#14181e;--line:#232a33;--text:#eef1f4;--mute:#7d8794;--gold:#f2b33d;--green:#4fd17a;--red:#ff5a4e;--nav:46px}
*{box-sizing:border-box}html,body{margin:0;height:100%;background:var(--bg);color:var(--text);font:15px "Segoe UI",system-ui,-apple-system,Roboto,sans-serif;overflow:hidden;-webkit-user-select:none;user-select:none;touch-action:manipulation}
button{font-family:inherit;color:inherit}
#pages{position:fixed;left:0;right:0;top:0;bottom:calc(var(--nav) + env(safe-area-inset-bottom));display:flex;overflow-x:auto;overflow-y:hidden;scroll-snap-type:x mandatory;scrollbar-width:none;overscroll-behavior-x:contain}
#pages::-webkit-scrollbar{display:none}.dragging #pages{overflow:hidden}
.pg{flex:0 0 100%;width:100%;height:100%;scroll-snap-align:start;scroll-snap-stop:always;padding:max(8px,env(safe-area-inset-top)) max(8px,env(safe-area-inset-right)) 4px max(8px,env(safe-area-inset-left));display:grid;gap:8px;grid-auto-flow:row dense;grid-auto-rows:minmax(0,1fr);grid-template-columns:repeat(var(--cols),minmax(0,1fr))}
.w{background:var(--panel);border-radius:12px;position:relative;overflow:hidden;min-height:0;min-width:0;container-type:size;padding:6px 10px;display:flex;flex-direction:column}
.lab{font-size:11px;letter-spacing:.08em;text-transform:uppercase;color:var(--mute);font-weight:600;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.num{font-variant-numeric:tabular-nums;font-weight:700;line-height:1;white-space:nowrap}
.c{flex:1;display:flex;flex-direction:column;align-items:center;justify-content:center;min-height:0;text-align:center}
.huge{font-size:min(66cqh,34cqw)}.w-gear .huge{font-size:min(80cqh,70cqw)}.big{font-size:min(44cqh,20cqw)}.mid{font-size:min(28cqh,13cqw)}.small{font-size:min(14cqh,6cqw)}
.unit{color:var(--mute);font-size:min(11cqh,13px);margin-top:4px}.gold{color:var(--gold)}.of{color:var(--mute);font-size:.5em}
.rows{flex:1;display:flex;flex-direction:column;justify-content:space-around;min-height:0}.rw{display:flex;justify-content:space-between;align-items:baseline;gap:8px}.rw .num{font-size:min(20cqh,11cqw)}
.tank{height:7px;background:#20262e;border-radius:4px;overflow:hidden;width:90%;margin-top:6px}.tank i{display:block;height:100%;background:var(--green);width:0}
.w-mirror{padding:0;background:#000}.w-mirror img{width:100%;height:100%;object-fit:contain;display:block}.w-mirror .c{position:absolute;inset:0;color:var(--mute);font-size:13px}
.revbar{display:flex;gap:3px;flex:1;min-height:8px;max-height:46px}.revbar i{flex:1;border-radius:3px;background:#20262e}
.revtxt{display:flex;justify-content:space-between;margin-top:4px;font-size:min(13px,22cqh);color:var(--mute)}.revtxt b{color:var(--text);font-variant-numeric:tabular-nums}
.w.shift{animation:fl .12s steps(2) infinite}@keyframes fl{50%{background:#3a1512}}
.tyres{flex:1;display:grid;grid-template-columns:1fr 1fr;gap:6px;min-height:0}.ty{border-radius:9px;border:2px solid var(--line);display:flex;flex-direction:column;align-items:center;justify-content:center;min-height:0;container-type:size}
@container (min-aspect-ratio:2/1){.tyres{grid-template-columns:repeat(4,1fr)}}
.ty .t{font-size:min(42cqh,30cqw)}.ty .d{font-size:min(15cqh,10cqw);color:var(--mute);margin-top:2px;font-variant-numeric:tabular-nums;white-space:nowrap}
.w canvas{position:absolute;left:4px;right:4px;top:20px;bottom:4px;width:calc(100% - 8px);height:calc(100% - 24px)}
.gv{position:absolute;right:10px;top:6px;font-size:11px;color:var(--mute);font-variant-numeric:tabular-nums}
.ctl{flex:1;display:grid;grid-template-columns:1fr;grid-template-rows:1fr auto;gap:6px;min-height:0}
@container (min-aspect-ratio:2/1){.ctl{grid-template-columns:1fr 1.6fr 1fr;grid-template-rows:1fr}.ctl .mi{order:-1}}
.ctl .v{display:flex;flex-direction:column;align-items:center;justify-content:center;min-height:0;container-type:size}.ctl .v .num{font-size:min(70cqh,34cqw)}.ctl .rg{color:var(--mute);font-size:min(14cqh,13px);margin-top:4px}
.ctl .bt{display:contents}.ctl button{border:0;border-radius:14px;background:#1d232b;font-weight:800;font-size:min(30cqh,15cqw,64px);min-height:min(34cqh,120px);touch-action:manipulation;cursor:pointer}
.ctl .pair{display:grid;grid-template-columns:1fr 1fr;gap:8px}@container (min-aspect-ratio:2/1){.ctl .pair{display:contents}}
.ctl button:active{background:#2c3540}.ctl button.sent{background:#3a3020;color:var(--gold)}.ctl button:disabled{opacity:.3}
.steps{display:flex;gap:3px;margin-top:8px;width:86%}.steps i{flex:1;height:7px;border-radius:4px;background:#20262e}.steps i.on{background:var(--gold)}
/* page bar */
#nav{position:fixed;left:0;right:0;bottom:0;height:calc(var(--nav) + env(safe-area-inset-bottom));padding-bottom:env(safe-area-inset-bottom);display:flex;align-items:center;justify-content:center;gap:6px;background:var(--bg)}
#nav button{border:0;background:none;color:var(--mute);font:700 26px/1 system-ui;width:48px;height:var(--nav);cursor:pointer}
#dots{display:flex;gap:7px;align-items:center}#dots i{width:7px;height:7px;border-radius:50%;background:#333b46;cursor:pointer}#dots i.on{background:var(--gold);width:9px;height:9px}
#pname{position:absolute;left:12px;color:var(--mute);font-size:12px;letter-spacing:.08em;text-transform:uppercase;font-weight:600;max-width:28%;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
#right{position:absolute;right:8px;display:flex;align-items:center;gap:2px}#conn{width:8px;height:8px;border-radius:50%;background:var(--red);margin-left:4px}#conn.on{background:var(--green)}
#editb{font-size:18px!important;width:40px!important}
#wait{position:fixed;left:0;right:0;top:0;bottom:var(--nav);display:flex;align-items:center;justify-content:center;flex-direction:column;gap:10px;background:rgba(11,13,16,.82);font-size:17px;color:var(--mute);text-align:center;pointer-events:none;padding:20px}
#wait b{color:var(--text);font-size:22px}.on #wait,.editing #wait{display:none}
/* edit mode */
.editing .w{outline:2px dashed #3a4554;outline-offset:-2px;touch-action:none;cursor:grab}.editing .w>*:not(.ed){opacity:.45;pointer-events:none}
.ed{display:none}.editing .ed{display:flex;position:absolute;top:4px;right:4px;gap:4px;z-index:3}
.ed button{border:0;border-radius:8px;background:#2a323d;color:var(--text);font:700 13px/1 system-ui;height:30px;min-width:34px;padding:0 8px;cursor:pointer}.ed .x{background:#4a1f1f}
.editing .w .wname{display:block}.wname{display:none;position:absolute;left:8px;bottom:6px;font-size:12px;color:var(--text);z-index:3;font-weight:600}
.w.drag{opacity:.6;outline-color:var(--gold)}.w.drop{outline:2px solid var(--gold)}
.addw{display:none}.editing .addw{display:flex;align-items:center;justify-content:center;border:2px dashed #3a4554;border-radius:12px;color:var(--mute);font-size:15px;font-weight:600;cursor:pointer;background:none;min-height:0}
#bar2{display:none}.editing #bar2{display:flex;position:fixed;left:0;right:0;bottom:calc(var(--nav) + env(safe-area-inset-bottom));gap:6px;padding:6px 8px;background:#10141a;border-top:1px solid #232a33;flex-wrap:nowrap;overflow-x:auto;scrollbar-width:none;z-index:5;align-items:center}#bar2>*{flex:0 0 auto}
.editing #pages{bottom:calc(var(--nav) + 50px + env(safe-area-inset-bottom))}
#bar2 button,#bar2 select{border:0;border-radius:9px;background:#222a34;color:var(--text);font:600 13px system-ui;height:36px;padding:0 11px;cursor:pointer}
#bar2 .done{background:var(--gold);color:#111;margin-left:auto}#bar2 .seg{display:flex;border-radius:9px;overflow:hidden}#bar2 .seg button{border-radius:0}#bar2 .seg button.on{background:#4a5566}
/* background, and the launcher's layout editor */
body.oled{--bg:#000;--panel:#000}body.oled .w{box-shadow:inset 0 0 0 1px #1c2229}html:has(body.oled){background:#000}
.studio #bar2,.studio #editb,.studio #wait{display:none!important}.studio.editing #pages{bottom:calc(var(--nav) + env(safe-area-inset-bottom))}
.studio.editing .w>*:not(.ed){opacity:1}.studio .wname{display:none!important}.studio.editing .w{outline-color:#2a323d}.studio.editing .w:hover{outline:2px solid #34c6b4}
.studio .ed{opacity:0;transition:opacity .12s}.studio .w:hover .ed{opacity:1}.studio .ed button{height:24px;min-width:26px;font-size:12px}
.studio .w-mirror{background:linear-gradient(#41546e,#62738a 48%,#2b2e33 49%,#1d1f23)}.studio .w-mirror .c{display:none}
#pick{display:none;position:fixed;inset:0;background:rgba(0,0,0,.6);z-index:9;align-items:flex-end;justify-content:center}#pick.open{display:flex}
#pick .sheet{background:#151a21;border-radius:16px 16px 0 0;width:min(640px,100%);max-height:80%;overflow:auto;padding:14px}#pick h3{margin:0 0 10px;font-size:16px}
#pick .list{display:grid;grid-template-columns:repeat(auto-fill,minmax(140px,1fr));gap:8px}#pick .list button{border:0;border-radius:10px;background:#222a34;color:var(--text);font:600 14px system-ui;padding:14px 8px;cursor:pointer;text-align:left}
#pick .list small{display:block;color:var(--mute);font-weight:400;font-size:11px;margin-top:3px}
</style></head><body><div id="pages"></div>
<div id="wait"><b>Waiting for a race</b><span id="waitwhy">Connecting to the game&hellip;</span></div>
<div id="bar2"><button id="pgL">&#9664; Move page</button><button id="pgR">Move page &#9654;</button><button id="pgAdd">+ Page</button><button id="pgDel">Delete page</button><button id="pgRen">Rename</button>
<div class="seg" id="orient"><button data-o="auto">Auto</button><button data-o="portrait">Portrait</button><button data-o="landscape">Landscape</button></div><button id="reset">Reset</button><button id="fs">Full screen</button><button class="done" id="done">Done</button></div>
<div id="nav"><span id="pname"></span><button id="prev" aria-label="Previous page">&lsaquo;</button><div id="dots"></div><button id="next" aria-label="Next page">&rsaquo;</button>
<span id="right"><button id="editb" aria-label="Edit layout" title="Edit layout">&#9998;</button><span id="conn"></span></span></div>
<div id="pick"><div class="sheet"><h3>Add to this page</h3><div class="list" id="plist"></div></div></div>
<script>
const $=id=>document.getElementById(id),Q=(s,r)=>[...(r||document).querySelectorAll(s)],P=new URLSearchParams(location.search);
// ---- widgets: what each draws (html) and how it fills in (up) from a reading j ----
function t(ms){if(!(ms>0)||ms>3.6e7)return'-';const m=Math.floor(ms/60000),s=(ms%60000)/1000;return m+':'+(s<10?'0':'')+s.toFixed(3);}
function f(v,d){return v>0?v.toFixed(d):'-';}
function tcol(c){if(!(c>-50))return'#232a33';if(c<60)return'#59a8ff';if(c<75)return'#7fd0e8';if(c<100)return'#4fd17a';if(c<112)return'#ff9d3a';return'#ff5a4e';}
const plan=j=>j.fuel>=0&&j.tank>0&&j.f_plan>0?j.fuel/j.f_plan:0;
const CTL={tcs:['TCS','Traction control',1],abs:['ABS','Anti-lock brakes',4],asm:['ASM','Stability management',3],brake_f:['Brake F','Front brake balance',5],brake_r:['Brake R','Rear brake balance',6],diff:['Centre diff','Front : rear split',2]};
const W={
mirror:{n:'Mirror',d:'Rear-view mirror video',h:()=>'<div class="c">Rear-view mirror<br>(Vulkan, in a race, mirror view)</div><img alt="">',init:e=>{const im=e.querySelector('img');im.style.display='none';
 const load=()=>{im.src='/mirror.mjpg?'+Date.now();};im.onload=()=>{im.style.display='';e.querySelector('.c').style.display='none';};im.onerror=()=>{im.style.display='none';e.querySelector('.c').style.display='';setTimeout(load,4000);};if(!FAKE)load();}},
revs:{n:'Revs',d:'Rev bar and shift light',h:()=>'<div class="revbar">'+'<i></i>'.repeat(24)+'</div><div class="revtxt"><span><b class="rpm">0</b> rpm</span><span>limit <b class="rmax">-</b></span></div>',
 up:(e,j)=>{const mx=j.rpm_max>0?j.rpm_max:9000,fr=Math.min(1,j.rpm/mx),n=24,lit=Math.round(fr*n);[...e.querySelector('.revbar').children].forEach((s,i)=>{const p=i/n;s.style.background=i<lit?(p<.6?'#4fd17a':p<.82?'#f2d03d':p<.92?'#ff9d3a':'#ff5a4e'):'#20262e';});
 e.querySelector('.rpm').textContent=Math.round(j.rpm);e.querySelector('.rmax').textContent=j.rpm_max>0?Math.round(j.rpm_max):'-';e.classList.toggle('shift',fr>=.965);}},
speed:{n:'Speed',d:'km/h',h:()=>'<div class="c"><div class="num huge v">0</div><div class="unit">km/h</div></div>',up:(e,j)=>e.querySelector('.v').textContent=Math.round(j.kmh)},
gear:{n:'Gear',d:'Gear',h:()=>'<div class="c"><div class="num huge gold v">N</div></div>',up:(e,j)=>e.querySelector('.v').textContent=j.gear<0?'R':j.gear==0?'N':j.gear},
position:{n:'Position',d:'Place in the race',h:()=>'<div class="lab">Position</div><div class="c"><div class="num big v">-</div></div>',up:(e,j)=>e.querySelector('.v').innerHTML=j.pos>0?j.pos+'<span class="of">/'+j.cars+'</span>':'-'},
lap:{n:'Lap',d:'Lap of laps',h:()=>'<div class="lab">Lap</div><div class="c"><div class="num big v">-</div></div>',up:(e,j)=>e.querySelector('.v').innerHTML=j.lap>0?j.lap+(j.laps>0?'<span class="of">/'+j.laps+'</span>':''):'-'},
laptime:{n:'Lap time',d:'This lap, live',h:()=>'<div class="lab">This lap</div><div class="c"><div class="num big v">-</div></div>',up:(e,j)=>e.querySelector('.v').textContent=t(j.lap_ms)},
times:{n:'Lap times',d:'Now, last, best',h:()=>'<div class="lab">Lap times</div><div class="rows"><div class="rw"><span class="lab">Now</span><span class="num a">-</span></div><div class="rw"><span class="lab">Last</span><span class="num b">-</span></div><div class="rw"><span class="lab">Best</span><span class="num c2" style="color:#c58cff">-</span></div></div>',
 up:(e,j)=>{e.querySelector('.a').textContent=t(j.lap_ms);e.querySelector('.b').textContent=t(j.last);e.querySelector('.c2').textContent=t(j.best);}},
delta:{n:'Last vs best',d:'Last lap against the best',h:()=>'<div class="lab">Last vs best</div><div class="c"><div class="num big v">-</div></div>',up:(e,j)=>{const v=e.querySelector('.v');if(j.last>0&&j.best>0){const d=(j.last-j.best)/1000;v.textContent=(d>=0?'+':'')+d.toFixed(3);v.style.color=d>0?'#ff9d3a':'#4fd17a';}else v.textContent='-';}},
racetime:{n:'Race time',d:'Since the start',h:()=>'<div class="lab">Race time</div><div class="c"><div class="num mid v">-</div></div>',up:(e,j)=>e.querySelector('.v').textContent=t(j.race_ms)},
fuel:{n:'Fuel',d:'Litres and laps left',h:()=>'<div class="lab">Fuel</div><div class="c"><div class="num big v">-</div><div class="num gold mid l" style="margin-top:4px"></div><div class="tank"><i></i></div></div>',
 up:(e,j)=>{const on=j.fuel>=0&&j.tank>0,p=plan(j);e.querySelector('.v').textContent=on?j.fuel.toFixed(1)+' L':'-';e.querySelector('.l').textContent=p?p.toFixed(1)+' laps':'';const b=e.querySelector('.tank i');
 b.style.width=on?Math.max(0,Math.min(100,j.fuel/j.tank*100))+'%':'0';b.style.background=on&&j.f_plan>0&&j.fuel<j.f_plan*2?'#ff5a4e':'#4fd17a';}},
fueluse:{n:'Fuel use',d:'Live L/lap, this lap, average',h:()=>'<div class="lab">Fuel use (L/lap)</div><div class="rows"><div class="rw"><span class="lab">Now</span><span class="num a">-</span></div><div class="rw"><span class="lab">This lap</span><span class="num b">-</span></div><div class="rw"><span class="lab">Projected</span><span class="num c2">-</span></div><div class="rw"><span class="lab">Average</span><span class="num d2">-</span></div></div>',
 up:(e,j)=>{e.querySelector('.a').textContent=f(j.f_now,2);e.querySelector('.b').textContent=f(j.f_lap,2);e.querySelector('.c2').textContent=f(j.f_proj,2);e.querySelector('.d2').textContent=f(j.f_avg,2);}},
fuelmap:{n:'Fuel map',d:'Control: map 1-6',ctl:1,h:()=>ctlHtml('Fuel map'),up:(e,j)=>ctlUp(e,j.fmap>0,j.fmap,1,6,j.fmap>0?Math.round(j.fmap_pow*100)+'% power · '+Math.round(j.fmap_fuel*100)+'% fuel':'Not in this build'),item:'fuelmap'},
tyres:{n:'Tyres',d:'Temperature and wear',h:()=>'<div class="lab">Tyres &middot; &deg;C &middot; wear</div><div class="tyres">'+[0,1,2,3].map(i=>'<div class="ty" data-t="'+i+'"><div class="num t">-</div><div class="d"></div></div>').join('')+'</div>',
 up:(e,j)=>Q('.ty',e).forEach(x=>{const i=+x.dataset.t,c=j.tyre[i];x.style.borderColor=tcol(c);x.style.background=tcol(c)+'22';x.querySelector('.t').textContent=c>-50?Math.round(c):'-';
 x.querySelector('.d').innerHTML='wear '+(j.wear[i]*100).toFixed(1)+'%'+(e.dataset.s=='L'?'<br>load '+j.load[i].toFixed(2)+' · slip '+j.slip[i].toFixed(2):'');})},
g:{n:'G-meter',d:'Lateral and long g',h:()=>'<div class="lab">G-force</div><div class="gv"></div><canvas></canvas>',up:(e,j)=>{e.querySelector('.gv').textContent='lat '+Math.abs(j.acc[0]/9.81).toFixed(2)+'  long '+Math.abs(j.acc[2]/9.81).toFixed(2);drawG(e);}},
};
for(const k in CTL)W['ctl_'+k]={n:CTL[k][0],d:'Control: '+CTL[k][1],ctl:1,item:k,h:()=>ctlHtml(CTL[k][0]),up:(e,j)=>{const v=j.rta&&j.rta[CTL[k][2]-1]||[0,0,0,0];
 ctlUp(e,v[0],v[1],v[2],v[3],!v[0]?'Not adjustable on this car':k=='asm'?'':(v[2]+' – '+v[3]),k=='asm'?(v[1]?'ON':'OFF'):k=='diff'?v[1]+':'+(100-v[1]):null);}};
function ctlHtml(name){return'<div class="lab">'+name+'</div><div class="ctl"><div class="v"><div class="num v1">-</div><div class="rg"></div><div class="steps"></div></div><div class="pair"><button class="mi" data-d="-1">&minus;</button><button class="pl" data-d="1">+</button></div></div>';}
function ctlUp(e,have,val,lo,hi,rg,txt){e.querySelector('.v1').textContent=!have?'–':(txt||val);e.querySelector('.rg').textContent=rg||'';const bs=Q('button',e);bs[0].disabled=!have||!LIVE||val<=lo;bs[1].disabled=!have||!LIVE||val>=hi;
 const st=e.querySelector('.steps'),n=Math.max(0,hi-lo);if(n>20||!have){st.innerHTML='';return;}if(st.children.length!==n){st.innerHTML='';for(let q=0;q<n;q++)st.appendChild(document.createElement('i'));}[...st.children].forEach((x,q)=>x.classList.toggle('on',q<val-lo));}
const trails=new WeakMap();
function drawG(e){const cv=e.querySelector('canvas'),r=cv.getBoundingClientRect(),d=devicePixelRatio||1;if(r.width<4)return;let tr=trails.get(e);if(!tr){tr=[];trails.set(e,tr);}
 if(LAST){tr.push([LAST.acc[0]/9.81,LAST.acc[2]/9.81]);if(tr.length>45)tr.shift();}cv.width=r.width*d;cv.height=r.height*d;const x=cv.getContext('2d');x.scale(d,d);
 const cx=r.width/2,cy=r.height/2,R=Math.min(cx,cy)-4,k=R/2;x.strokeStyle='#2a323c';x.lineWidth=1;for(const g of[.5,1,1.5,2]){x.beginPath();x.arc(cx,cy,g*k,0,7);x.stroke();}
 x.beginPath();x.moveTo(cx-R,cy);x.lineTo(cx+R,cy);x.moveTo(cx,cy-R);x.lineTo(cx,cy+R);x.stroke();x.fillStyle='#7d8794';x.font='10px system-ui';x.fillText('1g',cx+k+2,cy-3);
 tr.forEach((p,i)=>{x.fillStyle='rgba(242,179,61,'+(i/tr.length*.5)+')';x.beginPath();x.arc(cx+p[0]*k,cy-p[1]*k,3,0,7);x.fill();});const p=tr[tr.length-1];if(p){x.fillStyle='#f2b33d';x.beginPath();x.arc(cx+p[0]*k,cy-p[1]*k,7,0,7);x.fill();}}
// ---- layouts: sizes are [columns, rows] in a 6-column (portrait) or 12-column (landscape) grid ----
const SIZES={portrait:{S:[2,1],M:[3,2],L:[6,3],W:[6,1]},landscape:{S:[3,1],M:[4,2],L:[6,3],W:[12,1]}},COLS={portrait:6,landscape:12},ORDER=['S','M','L','W'];
const w=(t,s)=>({t,s}),pg=(name,ws)=>({name,w:ws});
const CTLPAGES=o=>[['TCS','tcs'],['ABS','abs'],['ASM','asm'],['Brake F','brake_f'],['Brake R','brake_r'],['Centre diff','diff']].map(([n,k])=>pg(n,o=='portrait'?[w('speed','S'),w('gear','S'),w('lap','S'),w('ctl_'+k,'L')]:[w('ctl_'+k,'L'),w('speed','S'),w('gear','S'),w('laptime','M')]));
const DEFAULT={v:1,orient:'auto',portrait:{pages:[pg('Drive',[w('mirror','W'),w('revs','W'),w('speed','M'),w('gear','M'),w('position','S'),w('lap','S'),w('fuel','S'),w('times','M'),w('tyres','M'),w('g','M'),w('fueluse','M')]),
 pg('Fuel',[w('fuel','M'),w('fueluse','M'),w('fuelmap','L'),w('lap','S'),w('laptime','S'),w('position','S')]),...CTLPAGES('portrait'),
 pg('Laps',[w('laptime','W'),w('times','L'),w('delta','M'),w('racetime','M'),w('position','S'),w('lap','S'),w('fuel','S')]),pg('Tyres',[w('tyres','L'),w('g','M'),w('speed','M'),w('revs','W')])]},
 landscape:{pages:[pg('Drive',[w('mirror','W'),w('revs','W'),w('times','M'),w('speed','M'),w('gear','M'),w('fuel','M'),w('tyres','M'),w('g','M')]),
 pg('Fuel',[w('fuel','M'),w('fueluse','M'),w('fuelmap','M'),w('lap','S'),w('laptime','S'),w('position','S'),w('speed','S')]),...CTLPAGES('landscape'),
 pg('Laps',[w('laptime','L'),w('times','L'),w('delta','S'),w('racetime','S'),w('position','S'),w('lap','S')]),pg('Tyres',[w('tyres','L'),w('g','L')])]}};
let LAYOUT=null,ORI='portrait',cur=0,LAST=null,LIVE=false,ws=null,EDIT=false;const STUDIO=P.get('studio')=='1',PREVIEW=P.get('preview')=='1'||STUDIO,FAKE=P.get('fake')=='1'||PREVIEW,KEEP=!FAKE||PREVIEW;
const clone=o=>JSON.parse(JSON.stringify(o));
function valid(l){return l&&l.portrait&&l.landscape&&Array.isArray(l.portrait.pages)&&Array.isArray(l.landscape.pages);}
function cacheGet(){try{const l=JSON.parse(localStorage.getItem('gt6layout'));return valid(l)?l:null;}catch(e){return null;}}
function tell(){if(STUDIO&&parent!==window)try{parent.postMessage('gt6:changed','*');}catch(e){}}
function save(){LAYOUT.saved=Date.now();tell();try{localStorage.setItem('gt6layout',JSON.stringify(LAYOUT));}catch(e){}if(KEEP)fetch('layout.json',{method:'POST',body:JSON.stringify(LAYOUT)}).catch(()=>{});}
function orientNow(){const o=P.get('orient')||LAYOUT.orient;return o=='portrait'||o=='landscape'?o:(innerWidth>innerHeight?'landscape':'portrait');}
// ---- building the pages ----
const pagesEl=$('pages'),dots=$('dots');
function build(){ORI=orientNow();const L=LAYOUT[ORI];if(!L.pages.length)L.pages.push(pg('Page',[]));document.documentElement.style.setProperty('--cols',COLS[ORI]);document.body.classList.toggle('oled',LAYOUT.bg=='oled');document.body.classList.toggle('studio',STUDIO);pagesEl.innerHTML='';dots.innerHTML='';
 L.pages.forEach((p,pi)=>{const s=document.createElement('section');s.className='pg';s.dataset.i=pi;p.w.forEach((x,wi)=>{if(W[x.t])s.appendChild(widget(x,pi,wi));});
 const a=document.createElement('button');a.className='addw';a.textContent='+ Add';a.style.gridColumn='span '+SIZES[ORI].S[0];a.onclick=()=>openPick(pi);s.appendChild(a);pagesEl.appendChild(s);
 const d=document.createElement('i');d.onclick=()=>go(pi);dots.appendChild(d);});
 Q('#orient button').forEach(b=>b.classList.toggle('on',b.dataset.o==(LAYOUT.orient||'auto')));cur=Math.min(cur,L.pages.length-1);requestAnimationFrame(()=>{go(cur,true);mark();});if(LAST)render(LAST);}
function widget(x,pi,wi){const d=W[x.t],e=document.createElement('div'),sz=SIZES[ORI][x.s]||SIZES[ORI].M;e.className='w w-'+x.t.replace(/^ctl_.*/,'ctl');e.dataset.s=x.s;e.dataset.pi=pi;e.dataset.wi=wi;
 e.style.gridColumn='span '+sz[0];e.style.gridRow='span '+sz[1];e.innerHTML=d.h()+'<div class="ed"><button class="sz">'+x.s+'</button><button class="x">&times;</button></div><div class="wname">'+d.n+'</div>';
 if(d.init)d.init(e);if(d.ctl)Q('.pair button',e).forEach(b=>b.onclick=()=>send(d.item,+b.dataset.d,b));
 e.querySelector('.sz').onclick=ev=>{ev.stopPropagation();x.s=ORDER[(ORDER.indexOf(x.s)+1)%ORDER.length];save();build();};
 e.querySelector('.x').onclick=ev=>{ev.stopPropagation();LAYOUT[ORI].pages[pi].w.splice(wi,1);save();build();};
 e.addEventListener('pointerdown',ev=>startDrag(ev,e));return e;}
function go(i,instant){const n=LAYOUT[ORI].pages.length;i=Math.max(0,Math.min(n-1,i));pagesEl.scrollTo({left:i*pagesEl.clientWidth,behavior:instant?'auto':'smooth'});}
function mark(){const i=Math.round(pagesEl.scrollLeft/Math.max(1,pagesEl.clientWidth));cur=i;Q('#dots i').forEach((d,k)=>d.classList.toggle('on',k===i));const p=LAYOUT[ORI].pages[i];$('pname').textContent=p?p.name:'';try{localStorage.setItem('gt6page',i);}catch(e){}tell();}
pagesEl.addEventListener('scroll',()=>{clearTimeout(pagesEl._t);pagesEl._t=setTimeout(mark,60);});
$('prev').onclick=()=>go(cur-1);$('next').onclick=()=>go(cur+1);addEventListener('keydown',e=>{if(e.key==='ArrowLeft')go(cur-1);if(e.key==='ArrowRight')go(cur+1);});
let lastOri=null;addEventListener('resize',()=>{if(!LAYOUT)return;if(orientNow()!==ORI)build();else go(cur,true);});
// ---- edit mode ----
function setEdit(on){EDIT=on;document.body.classList.toggle('editing',on);requestAnimationFrame(()=>go(cur,true));}
$('editb').onclick=()=>setEdit(!EDIT);$('done').onclick=()=>setEdit(false);
const pages=()=>LAYOUT[ORI].pages;
$('pgL').onclick=()=>{if(cur<1)return;const p=pages();[p[cur-1],p[cur]]=[p[cur],p[cur-1]];cur--;save();build();};
$('pgR').onclick=()=>{const p=pages();if(cur>=p.length-1)return;[p[cur+1],p[cur]]=[p[cur],p[cur+1]];cur++;save();build();};
$('pgAdd').onclick=()=>{pages().splice(cur+1,0,pg('Page '+(pages().length+1),[]));cur++;save();build();};
$('pgDel').onclick=()=>{if(pages().length<2||!confirm('Delete the page "'+pages()[cur].name+'"?'))return;pages().splice(cur,1);save();build();};
$('pgRen').onclick=()=>{const n=prompt('Page name',pages()[cur].name);if(n){pages()[cur].name=n.slice(0,24);save();build();}};
$('reset').onclick=()=>{if(!confirm('Put back the default '+ORI+' layout?'))return;LAYOUT[ORI]=clone(DEFAULT[ORI]);save();build();};
Q('#orient button').forEach(b=>b.onclick=()=>{LAYOUT.orient=b.dataset.o;save();const want=b.dataset.o;
 if(want!='auto'&&screen.orientation&&screen.orientation.lock)screen.orientation.lock(want).catch(()=>{});else if(screen.orientation&&screen.orientation.unlock)try{screen.orientation.unlock();}catch(e){}build();});
$('fs').onclick=()=>{const d=document.documentElement;try{if(document.fullscreenElement)document.exitFullscreen();else if(d.requestFullscreen)d.requestFullscreen().catch(()=>{});}catch(e){}};
function openPick(pi){const l=$('plist');l.innerHTML='';Object.keys(W).forEach(k=>{const b=document.createElement('button');b.innerHTML=W[k].n+'<small>'+W[k].d+'</small>';
 b.onclick=()=>{pages()[pi].w.push(w(k,k=='revs'||k=='mirror'?'W':W[k].ctl?'L':'M'));$('pick').classList.remove('open');save();build();};l.appendChild(b);});$('pick').classList.add('open');}
$('pick').onclick=e=>{if(e.target.id=='pick')$('pick').classList.remove('open');};
// drag to reorder (edit mode): the widget moves before the one it is dropped on
let drag=null;
function startDrag(ev,e){if(!EDIT||ev.target.closest('.ed'))return;ev.preventDefault();drag={e,pi:+e.dataset.pi,wi:+e.dataset.wi,over:null};e.classList.add('drag');document.body.classList.add('dragging');e.setPointerCapture(ev.pointerId);
 e.onpointermove=m=>{e.style.pointerEvents='none';const o=document.elementFromPoint(m.clientX,m.clientY);e.style.pointerEvents='';const t=o&&o.closest('.w');Q('.w.drop').forEach(x=>x.classList.remove('drop'));
  drag.over=t&&t!==e&&+t.dataset.pi===drag.pi?t:null;if(drag.over)drag.over.classList.add('drop');};
 e.onpointerup=e.onpointercancel=()=>{e.onpointermove=e.onpointerup=e.onpointercancel=null;document.body.classList.remove('dragging');e.classList.remove('drag');
  if(drag.over){const list=pages()[drag.pi].w,item=list.splice(drag.wi,1)[0];list.splice(+drag.over.dataset.wi,0,item);save();build();}else Q('.w.drop').forEach(x=>x.classList.remove('drop'));drag=null;};}
// ---- data ----
function send(item,delta,b){if(!ws||ws.readyState!==1||!LIVE)return;ws.send(JSON.stringify({cmd:'step',item,delta}));b.classList.add('sent');setTimeout(()=>b.classList.remove('sent'),250);}
function render(j){LAST=j;LIVE=!!j.active;document.body.classList.toggle('on',LIVE);if(!LIVE)$('waitwhy').textContent='Connected. The pages fill in when a race starts.';
 Q('.w').forEach(e=>{const x=LAYOUT[ORI].pages[+e.dataset.pi].w[+e.dataset.wi];if(!x)return;const d=W[x.t];if(d&&d.up&&LIVE)try{d.up(e,j);}catch(_){}});if(!LIVE)Q('.ctl button').forEach(b=>b.disabled=true);}
const FAKEJ={active:true,rpm:7350,rpm_max:7800,kmh:187.4,gear:4,fuel:38.6,tank:65,laps:5,lap:3,best:98234,last:99012,race_ms:231456,lap_ms:34567,pos:2,cars:12,tyre:[86,91,78,82],wear:[0.031,0.036,0.022,0.024],load:[0.62,0.66,0.41,0.43],slip:[0.01,0.02,-0.03,-0.02],acc:[7.2,0,-4.1],ride:0.12,oil:0,f_avg:2.84,f_now:2.97,f_100km:31.2,f_lap:1.02,f_proj:2.91,f_plan:2.84,rta:[[1,3,0,10],[1,40,5,50],[1,1,0,1],[1,2,0,10],[1,5,0,10],[1,6,0,10]],fmap:2,fmap_pow:0.97,fmap_fuel:0.93,mfd:0};
function connect(){try{ws=new WebSocket('ws://'+location.host+'/ws');}catch(e){return poll();}ws.onopen=()=>$('conn').classList.add('on');ws.onmessage=e=>{try{render(JSON.parse(e.data));}catch(_){}};
 ws.onclose=()=>{$('conn').classList.remove('on');LIVE=false;document.body.classList.remove('on');$('waitwhy').textContent='Not connected to the game. Retrying…';setTimeout(connect,1500);};}
async function poll(){try{render(await(await fetch('/state.json',{cache:'no-store'})).json());$('conn').classList.add('on');}catch(e){$('conn').classList.remove('on');}setTimeout(poll,50);}
// ---- keep the screen on while the dashboard is open ----
let WL=null;const NS=document.createElement('video');NS.muted=true;NS.loop=true;NS.setAttribute('muted','');NS.setAttribute('playsinline','');NS.setAttribute('aria-hidden','true');
NS.style.cssText='position:fixed;left:0;top:0;width:100vw;height:100vh;object-fit:cover;opacity:.01;pointer-events:none;z-index:-1';
NS.src='data:video/mp4;base64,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';
async function awake(){if(FAKE||document.visibilityState!=='visible')return;
 if('wakeLock' in navigator&&window.isSecureContext){try{if(!WL){WL=await navigator.wakeLock.request('screen');WL.addEventListener('release',()=>{WL=null;});}return;}catch(e){}}
 if(!NS.parentNode)document.body.appendChild(NS);if(NS.paused){const p=NS.play();if(p&&p.catch)p.catch(()=>{});}}
document.addEventListener('visibilitychange',awake);addEventListener('pointerdown',awake,true);addEventListener('touchend',awake,true);
// ---- for the launcher's layout editor (?studio=1): its panel reads and changes the layout through this ----
// (a gauge ticked off and on again goes back where it was, at its old size)
const GONE={};window.gt6={W,pg,w,DEFAULT,clone,save,build,get layout(){return LAYOUT;},get ori(){return ORI;},get cur(){return cur;},show:i=>{cur=i;build();},
 add:t=>{const l=pages()[cur].w,g=GONE[ORI+cur+t];if(g)l.splice(Math.min(g.i,l.length),0,g.x);else l.push(w(t,t=='revs'||t=='mirror'?'W':W[t].ctl?'L':'M'));save();build();},
 remove:t=>{const l=pages()[cur].w;for(let i=l.length-1;i>=0;i--)if(l[i].t==t){GONE[ORI+cur+t]={i,x:l[i]};l.splice(i,1);}save();build();}};
// ---- start: the PC's saved layout, else the cached one, else the default ----
(async()=>{LAYOUT=cacheGet();if(KEEP)try{const r=await(await fetch('layout.json',{cache:'no-store'})).json();if(valid(r)&&(PREVIEW||!LAYOUT||(r.saved||0)>=(LAYOUT.saved||0)))LAYOUT=r;else if(!valid(r))LAYOUT=null;}catch(e){}  // (no file on the PC: the default, as the game shows; the cache only when the PC can't be reached)
 if(!valid(LAYOUT))LAYOUT=clone(DEFAULT);try{cur=+localStorage.getItem('gt6page')||0;}catch(e){}if(P.get('page'))cur=+P.get('page');build();if(P.get('edit')=='1'||STUDIO)setEdit(true);tell();
 if(FAKE){$('conn').classList.add('on');const tick=k=>{FAKEJ.acc[0]=7.2*Math.sin(k/6);FAKEJ.acc[2]=-4.1*Math.cos(k/6);render(FAKEJ);};for(let k=0;k<30;k++)tick(k);}else if('WebSocket' in window)connect();else poll();awake();
 if(!FAKE)setInterval(async()=>{if(EDIT||document.visibilityState!=='visible')return;try{const r=await(await fetch('layout.json',{cache:'no-store'})).json();
  if(valid(r)&&(r.saved||0)>(LAYOUT.saved||0)){LAYOUT=r;try{localStorage.setItem('gt6layout',JSON.stringify(r));}catch(e){}build();}}catch(e){}},4000);})();  // (a layout changed in the launcher shows up within a few seconds)
</script></body></html>)HTML";
}  // namespace
