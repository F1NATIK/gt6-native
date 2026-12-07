// The launcher's phone screen layout editor (HUD page > Phone tab), served at /phone/studio by editor_host.inc and shown
// in its own WebView2 view (hud_page.inc). The phone's own page (runtime/core/phone_page.inc, ?studio=1) sits in a
// phone-shaped frame with sample data; the panel beside it ticks gauges on and off for the page shown, manages pages,
// picks the background and resets or clears. Everything saves to phone-layout.json next to GT6.exe through the
// phone page itself (window.gt6), so the launcher, the phone and the game read one file.
namespace phonestudio {
const char kStudio[] = R"HTML(<!doctype html><html><head><meta charset="utf-8"><title>Phone screen layout</title><style>
:root{--bg:#0e1116;--card:#171b22;--ctrl:#222730;--hi:#2c323d;--line:#2c333e;--text:#e9edf2;--mute:#8b95a5;--dim:#5c6573;--teal:#34c6b4;--teald:#1b4846}
*{box-sizing:border-box}html,body{margin:0;height:100%;background:var(--bg);color:var(--text);font:14px "Segoe UI",system-ui,sans-serif;overflow:hidden;user-select:none}
button{font:inherit;color:inherit;cursor:pointer}
#app{display:grid;grid-template-columns:minmax(0,1fr) 300px;grid-template-rows:auto minmax(0,1fr) auto;gap:14px 18px;height:100%;padding:2px 2px 4px}
.seg{display:flex;background:var(--ctrl);border-radius:8px;padding:2px;gap:2px;width:max-content}
.seg button{border:0;background:none;border-radius:6px;padding:8px 22px;color:var(--mute)}.seg button:hover{background:var(--hi)}
.seg button.on{background:var(--teal);color:#06231f;font-weight:600}
#stage{grid-column:1;grid-row:2;position:relative;border-radius:10px;background:#0a0c10;border:1px solid #1d222a;
 background-image:linear-gradient(#141920 1px,transparent 1px),linear-gradient(90deg,#141920 1px,transparent 1px);background-size:24px 24px;display:flex;align-items:center;justify-content:center;min-height:0}
#phone{position:absolute;border-radius:26px;background:#030405;padding:9px;box-shadow:0 0 0 1px #2a313b,0 18px 40px rgba(0,0,0,.5)}
#phone iframe{display:block;border:0;border-radius:18px;background:#0b0d10;transform-origin:0 0}
#hint{grid-column:1;grid-row:3;color:var(--dim);font-size:12px}
#panel{grid-column:2;grid-row:1/4;background:var(--card);border-radius:10px;padding:16px;display:flex;flex-direction:column;gap:10px;min-height:0}
h4{margin:2px 0 0;font-size:11px;letter-spacing:.1em;color:var(--mute);font-weight:600}
#pages{display:flex;flex-wrap:wrap;gap:6px}#pages button{border:0;border-radius:7px;background:var(--ctrl);padding:6px 10px;font-size:12px;color:var(--mute)}
#pages button:hover{background:var(--hi)}#pages button.on{background:var(--teald);color:#c9f6ee;font-weight:600}
.tools{display:flex;gap:6px}.tools button{flex:1;border:0;border-radius:7px;background:var(--ctrl);padding:6px 4px;font-size:12px;color:var(--mute)}.tools button:hover{background:var(--hi);color:var(--text)}
#list{flex:1;overflow-y:auto;min-height:80px;margin-right:-8px;padding-right:4px;scrollbar-width:thin;scrollbar-color:#2c333e transparent}
.it{display:flex;align-items:center;gap:10px;padding:5px 2px;cursor:pointer;border-radius:6px}.it:hover{background:#1c2129}
.box{flex:0 0 20px;height:20px;border-radius:5px;border:2px solid #39414d;display:flex;align-items:center;justify-content:center}
.it.on .box{background:var(--teal);border-color:var(--teal)}.it.on .box:after{content:"";width:5px;height:10px;border:solid #06231f;border-width:0 2.5px 2.5px 0;transform:translateY(-1px) rotate(45deg)}
.it b{font-weight:400}.it small{color:var(--dim);margin-left:auto;font-size:11px;white-space:nowrap}
.sm{color:var(--dim);font-size:12px;line-height:1.4}
.row{display:flex;align-items:center;justify-content:space-between;gap:8px}.row .seg button{padding:6px 12px;font-size:12px}
.btns{display:flex;gap:8px}.btns button{flex:1;border:1px solid var(--line);border-radius:8px;background:none;padding:9px 6px}.btns button:hover{background:var(--hi)}
</style></head><body><div id="app">
<div class="seg" id="ori"><button data-o="portrait">Phone upright</button><button data-o="landscape">Phone sideways</button></div>
<div id="stage"><div id="phone"><iframe id="f" title="Phone screen"></iframe></div></div>
<div id="hint">Drag a box to move it. Its size button steps through S, M, L and W (a full-width strip); &times; takes it off. + Add on the phone works too.</div>
<div id="panel">
 <h4>PAGES</h4><div id="pages"></div>
 <div class="tools"><button id="mvL">&#9664; Move</button><button id="mvR">Move &#9654;</button><button id="ren">Rename</button><button id="del">Delete</button></div>
 <h4>ON THIS PAGE</h4><div id="list"></div>
 <div class="sm">Tick a gauge to add it to this page, untick to take it off.</div>
 <div class="row"><span class="sm">Background</span><div class="seg" id="bg"><button data-b="grey">Dark grey</button><button data-b="oled">Black (OLED)</button></div></div>
 <div class="btns"><button id="reset">Reset this layout</button><button id="clear">Clear this page</button></div>
 <div class="sm">Saved on this PC. A phone with the dashboard open picks changes up within a few seconds, and keeps its screen on while it's open.</div>
</div></div>
<script>
const $=id=>document.getElementById(id),f=$('f');let ORI=localStorage.getItem('gt6studio_ori')||'portrait';
const G=()=>{try{return f.contentWindow.gt6;}catch(e){return null;}};
// the phone page is laid out at a real phone's size (CSS pixels of a 6.1-6.2" phone) and scaled down to fit, so it looks
// as it will on the phone, labels and all
function fit(){const s=$('stage'),W=s.clientWidth-58,H=s.clientHeight-58,DW=ORI=='portrait'?393:852,DH=ORI=='portrait'?852:393,k=Math.min(1,W/DW,H/DH);
 const p=$('phone');p.style.width=(DW*k+18)+'px';p.style.height=(DH*k+18)+'px';f.style.width=DW+'px';f.style.height=DH+'px';f.style.transform='scale('+k+')';}
function load(){fit();f.src='/phone/?studio=1&orient='+ORI;document.querySelectorAll('#ori button').forEach(b=>b.classList.toggle('on',b.dataset.o==ORI));}
document.querySelectorAll('#ori button').forEach(b=>b.onclick=()=>{if(ORI==b.dataset.o)return;ORI=b.dataset.o;localStorage.setItem('gt6studio_ori',ORI);load();});
function panel(){const g=G();if(!g||!g.layout)return;const L=g.layout,ps=L[g.ori].pages,cur=Math.min(g.cur,ps.length-1),pg=ps[cur],have=new Set(pg?pg.w.map(x=>x.t):[]);
 const pe=$('pages');pe.innerHTML='';ps.forEach((p,i)=>{const b=document.createElement('button');b.textContent=p.name;b.className=i==cur?'on':'';b.onclick=()=>g.show(i);pe.appendChild(b);});
 const add=document.createElement('button');add.textContent='+ Page';add.onclick=()=>{ps.splice(cur+1,0,g.pg('Page '+(ps.length+1),[]));g.save();g.show(cur+1);};pe.appendChild(add);
 const l=$('list'),top=l.scrollTop;l.innerHTML='';Object.keys(g.W).forEach(k=>{const d=g.W[k],e=document.createElement('div');e.className='it'+(have.has(k)?' on':'');
  e.innerHTML='<span class="box"></span><b></b><small></small>';e.querySelector('b').textContent=d.n;e.querySelector('small').textContent=d.d;
  e.onclick=()=>have.has(k)?g.remove(k):g.add(k);l.appendChild(e);});l.scrollTop=top;
 document.querySelectorAll('#bg button').forEach(b=>b.classList.toggle('on',b.dataset.b==(L.bg||'grey')));}
addEventListener('message',e=>{if(e.data==='gt6:changed')panel();});f.onload=()=>setTimeout(panel,50);addEventListener('resize',fit);
const cur=()=>G().cur,pages=()=>G().layout[G().ori].pages;
$('mvL').onclick=()=>{const g=G(),p=pages(),c=cur();if(c<1)return;[p[c-1],p[c]]=[p[c],p[c-1]];g.save();g.show(c-1);};
$('mvR').onclick=()=>{const g=G(),p=pages(),c=cur();if(c>=p.length-1)return;[p[c+1],p[c]]=[p[c],p[c+1]];g.save();g.show(c+1);};
$('ren').onclick=()=>{const g=G(),p=pages()[cur()],n=prompt('Page name',p.name);if(n){p.name=n.slice(0,24);g.save();g.build();}};
$('del').onclick=()=>{const g=G(),p=pages(),c=cur();if(p.length<2||!confirm('Delete the page "'+p[c].name+'"?'))return;p.splice(c,1);g.save();g.show(Math.max(0,c-1));};
document.querySelectorAll('#bg button').forEach(b=>b.onclick=()=>{const g=G();g.layout.bg=b.dataset.b;g.save();g.build();});
$('reset').onclick=()=>{const g=G();if(!confirm('Put back the default '+(g.ori=='portrait'?'upright':'sideways')+' layout?'))return;g.layout[g.ori]=g.clone(g.DEFAULT[g.ori]);g.save();g.show(0);};
$('clear').onclick=()=>{const g=G(),p=pages()[cur()];if(!p.w.length||!confirm('Take every gauge off "'+p.name+'"?'))return;p.w=[];g.save();g.build();};
load();
</script></body></html>)HTML";
}  // namespace phonestudio
