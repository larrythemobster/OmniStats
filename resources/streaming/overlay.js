(() => {
"use strict";
const scriptUrl=document.currentScript.src;
const kinds=["rank","mmr","session","history","graph","match","lobby","streak"];
const titles={rank:"Current rank",mmr:"Session MMR",session:"Session statistics",history:"Recent games",graph:"MMR history",match:"Live match",lobby:"Lobby ranks",streak:"Session streak"};
const q=new URLSearchParams(location.search);
const node=(tag,cls,text)=>{const n=document.createElement(tag);if(cls)n.className=cls;if(text!=null)n.textContent=String(text);return n;};
const append=(p,...children)=>{children.forEach(c=>p.append(c));return p;};
const sign=n=>n==null?"–":n>0?"+"+n:String(n);
const resultClass=n=>n>0?"win":n<0?"loss":"";
const value=n=>n==null?"–":n;
function metric(label,v,cls){return append(node("div","metric"),node("span","label",label),node("span","value "+(cls||""),value(v)));}
function metrics(...items){return items.length?append(node("div","metrics"),...items):empty("No metrics selected");}
function icon(tier){const img=node("img");img.alt="";img.src=new URL("../images/Tiers/"+(Number.isInteger(tier)&&tier>=0&&tier<=23?tier:0)+".png",scriptUrl).href;return img;}
const empty=(s="Waiting for match data")=>node("div","empty",s);
function graph(points,baseline){
 if(!points||points.length<2||!points.every(Number.isFinite))return empty("Not enough MMR history");
 const NS="http://www.w3.org/2000/svg",svg=document.createElementNS(NS,"svg");
 svg.setAttribute("viewBox","0 0 420 136");
 svg.setAttribute("preserveAspectRatio","none");
 const start=Number.isFinite(baseline)?baseline:points[0];
 const min=Math.min(...points,start)-5,max=Math.max(...points,start)+5;
 const x=i=>3+i*414/(points.length-1),y=n=>136*(max-n)/(max-min);
 const el=(tag,attrs)=>{const e=document.createElementNS(NS,tag);Object.entries(attrs).forEach(([k,v])=>e.setAttribute(k,v));svg.append(e);};
 const scale=node("div","graph-scale");
 for(const n of [max,(min+max)/2,min]){
  el("line",{x1:0,x2:420,y1:y(n),y2:y(n),stroke:"var(--grid)"});
  scale.append(node("span","",Math.round(n)));
 }
 if(Number.isFinite(baseline))el("line",{x1:0,x2:420,y1:y(start),y2:y(start),stroke:"var(--baseline)","stroke-dasharray":"4 4"});
 el("polyline",{points:points.map((n,i)=>x(i)+","+y(n)).join(" "),fill:"none",stroke:"var(--graph)","stroke-width":3,"stroke-linejoin":"round","stroke-linecap":"round"});
 const range=append(node("div","graph-range"),node("span","","Start "+points[0]),node("span","","Now "+points[points.length-1]));
 return append(node("div","graph mono"),scale,svg,range);
}
function selectedFields(items,options){const fields=options.fields==null?null:options.fields.split(",");return items.filter(([id])=>!fields||fields.includes(id)).map(([,label,v,cls])=>metric(label,v,cls));}
function lobbyRoster(players,options,romanDivisions=true){
 const roster=node("div","stream-roster"+(options.layout==="horizontal"?" roster-horizontal":""));
 let anonymousIndex=0;
 for(const [team,label] of [[0,"BLUE"],[1,"ORANGE"]]){
  const group=node("div","roster-team "+(team===0?"blue":"orange"));
  group.append(append(node("div","roster-heading"),node("span","team-line"),node("strong","",label)));
  const sorted=players.filter(p=>p.team===team).sort((a,b)=>(b.mmr??0)-(a.mmr??0)||String(a.name||"").localeCompare(String(b.name||"")));
  if(!sorted.length)group.append(empty("Waiting for players"));
  sorted.forEach(p=>{
   const card=node("div","roster-player"+(p.self?" self":""));
   const crest=append(node("div","roster-crest"),icon(p.tierIcon));
   const div=Number(p.division)||0, tier=Number(p.tierIcon)||0;
   if(Number.isInteger(div)&&div>=1&&div<=4&&tier>=1&&tier<=21){
    const emblem=node("img","division-emblem");
    emblem.alt="Division "+(romanDivisions?["I","II","III","IV"][div-1]:div);
    emblem.src=new URL("../images/Divisions/"+(div-1+(romanDivisions?0:4))+".png",scriptUrl).href;
    crest.append(emblem);
   }
   const name=options.hideNames==="1"?(p.self?"You":"Player "+(++anonymousIndex)):p.name||"Player";
   const headline=append(node("div","roster-headline"),node("strong","roster-name",name));
   if(p.streak)headline.append(node("strong","roster-streak "+resultClass(p.streak),(p.streak>0?"W":"L")+Math.abs(p.streak)));
   if(p.platform&&options.hideNames!=="1")headline.append(node("span","roster-badge",p.platform));
   const chips=append(node("div","roster-chips"),node("span","roster-chip mono",[(p.playlist||""),p.mmr==null?"–":p.mmr].filter(Boolean).join(" ")));
   if(p.matches>0)chips.append(node("span","roster-chip",p.matches+" matches"));
   if(p.wins>=0)chips.append(node("span","roster-chip",p.wins+" wins"));
   const identity=append(node("div","roster-identity"),headline,chips);
   card.append(crest,identity);
   if(p.self)card.append(node("span","roster-badge roster-you","YOU"));
   else if(p.tier)card.append(node("span","roster-tier",p.tier));
   group.append(card);
  });
  roster.append(group);
 }
 return roster;
}

function render(kind,d,options={}){
 const w=node("section","widget"+(options.layout==="vertical"?" vertical":""));w.dataset.widget=kind;
 if(options.title!=="0")w.append(node("h2","heading",kind==="match"&&d.match?.retained?"Last match":titles[kind]||"OmniStats"));
 const s=d.session||{},r=d.rank||{},m=d.match||{};
 switch(kind){
 case "rank": if(r.mmr==null){w.append(empty("Rank unavailable"));break;}w.append(append(node("div","rank"),icon(r.tierIcon),append(node("div"),node("strong","",r.tier||"Rank unavailable"),node("span","label",[r.playlist,r.division].filter(Boolean).join(" · "))),node("span","value",r.mmr)));break;
 case "mmr":w.append(metrics(...selectedFields([["change","MMR change",sign(s.mmrChange),resultClass(s.mmrChange)],["start","Start",s.startMmr],["current","Current",r.mmr]],options)));break;
 case "session":w.append(metrics(...selectedFields([["wins","Wins",s.wins,"win"],["losses","Losses",s.losses,"loss"],["winrate","Win rate",s.winRate==null?null:s.winRate.toFixed(1)+"%"]],options)));break;
 case "history":if(!d.history?.length){w.append(empty("No recent matches"));break;}w.append(append(node("div","results"),...d.history.slice(0,20).map(g=>{const n=node("span","result "+(g.win?"win":"loss"),g.win?"W":"L");n.title=[g.playlist,g.score,(g.change==null?null:sign(g.change))].filter(Boolean).join(" · ");return n;})));break;
 case "graph":w.append(graph(d.graph?.points,d.graph?.baseline));break;
 case "match":{
  if(!m.active){w.append(empty("Not in a match"));break;}
  const clock=node("span","clock");
  if(m.retained||options.title==="0")clock.append(node("strong","phase",m.retained?"Final":"Live"));
  clock.append(node("span","",m.clock||"–"));
  w.append(append(node("div","score"),node("span","blue",m.blue),clock,node("span","orange",m.orange)),
           metrics(...selectedFields([["goals","Goals",m.goals],["assists","Assists",m.assists],["saves","Saves",m.saves],["shots","Shots",m.shots]],options)));
  break;
 }
 case "lobby":if(!d.lobby?.length){w.append(empty("Lobby unavailable"));break;}w.append(lobbyRoster(d.lobby,options,d.romanDivisions));break;
 case "streak":w.append(metrics(metric("Current streak",s.streak==null?"–":s.streak===0?"0":Math.abs(s.streak)+(s.streak>0?" W":" L"),resultClass(s.streak))));break;
 default:w.append(empty("Unknown widget"));
 }
 if(d.brand)w.append(node("span","brand","omnistats.org"));
 return w;
}
const colorKeys=["bg","card","text","muted","accent","win","loss","border","graph","baseline","grid","roster","roster-self","badge"];
function theme(root,palette={},opts={}){
 for(const k of colorKeys){const v=palette[k];if(typeof v==="string"&&CSS.supports("color",v))root.style.setProperty("--"+k,v);}
 const opacity=opts.opacity!=null&&Number.isFinite(+opts.opacity)?Math.max(0,Math.min(1,+opts.opacity)):1;
 root.style.setProperty("--opacity",opacity);
 if(opts.size!=null&&Number.isFinite(+opts.size))root.style.setProperty("--size",Math.max(10,Math.min(72,+opts.size))+"px");
 const family=(v,fallback)=>typeof v==="string"&&v.length>0&&v.length<=100?JSON.stringify(v)+","+fallback:fallback;
 root.style.setProperty("--font",family(palette.fontUi,"Inter,sans-serif"));
 root.style.setProperty("--number-font",family(palette.fontMono,"JetBrains,monospace"));
 root.style.setProperty("--display-font",family(palette.fontDisplay,"Russo,sans-serif"));
 const fonts={ui:"Inter",mono:"JetBrains",display:"Russo"};if(fonts[opts.font]){root.style.setProperty("--font",fonts[opts.font]+",sans-serif");root.style.setProperty("--number-font",fonts[opts.font]);root.style.setProperty("--display-font",fonts[opts.font]);}
  for(const k of colorKeys){if(/^#[0-9a-f]{6}$/i.test(opts[k]||""))root.style.setProperty("--"+k,opts[k]);}
  if(/^#[0-9a-f]{6}$/i.test(opts.card||""))for(const k of ["roster","roster-self","badge"])root.style.setProperty("--"+k,opts.card);
 // Keep transparent sources readable over both a bright arena and dark menus.
 const bg=root.style.getPropertyValue("--bg");
 const translucent=opacity*(/^#[0-9a-f]{8}$/i.test(bg)?parseInt(bg.slice(7),16)/255:1)<.8;
 const text=root.style.getPropertyValue("--text");
 const rgb=parseInt(text.slice(1,7),16);
 const dark=Number.isFinite(rgb)&&.213*(rgb>>16)+.715*((rgb>>8)&255)+.072*(rgb&255)<118;
 root.style.setProperty("--halo",dark?"white":"black");
 root.style.setProperty("--division-ink",`brightness(${dark?0.18:1})${translucent?" drop-shadow(0 0 1px var(--halo))":""}`);
 root.style.setProperty("--edge",translucent?"0 0 1px var(--halo),0 0 2px var(--halo),0 1px 3px var(--halo)":"0 0 transparent");
 root.style.setProperty("--plot-edge",translucent?"drop-shadow(0 0 1px var(--halo)) drop-shadow(0 0 2px var(--halo))":"none");
 if(!/^#[0-9a-f]{6}$/i.test(opts.graph||"")&&CSS.supports("color","color-mix(in srgb, black, white)")){
  root.style.setProperty("--graph",`color-mix(in srgb, ${palette.graph||"#345db4"} 70%, var(--text))`);
 }
 for(const k of ["card","roster","roster-self","badge"]){
  const raw=root.style.getPropertyValue("--"+k)||root.style.getPropertyValue("--card")||"#0e0e0ebf";
  const hex=/^#([0-9a-f]{6})([0-9a-f]{2})?$/i.exec(raw);
  if(!hex)continue;
  const n=parseInt(hex[1],16),a=hex[2]?parseInt(hex[2],16)/255:1;
  root.style.setProperty("--"+k+"-alpha","rgba("+(n>>16)+","+((n>>8)&255)+","+(n&255)+","+(a*opacity)+")");
 }
}
const numeric=/^([+-]?)(\d+(?:\.(\d+))?)(%?)$/;
const amount=text=>{const m=numeric.exec(text);return m?+(m[1]+m[2]):NaN;};
// Results that were not there before. Zero when the lists do not overlap, such as after an account switch.
function newResults(old,next){
 const count=old?.length?(next||[]).findIndex(g=>g.id!=null&&g.id===old[0].id):-1;
 return count>0&&count<=3?count:0;
}
function extendsLine(old=[],next=[]){
 const same=(a,b)=>a.length===b.length&&a.every((n,i)=>n===b[i]);
 return next.length>1&&(old.length<2||same(old,next.slice(0,-1))||same(old.slice(1),next.slice(0,-1)));
}
function roll(el,from,to,ms=450){
 const end=numeric.exec(to),start=amount(from);
 if(!end||Number.isNaN(start))return;
 const plus=/^\+/.test(from+to)||to.startsWith("+"),digits=(end[3]||"").length,began=performance.now();
 const show=n=>{const fixed=(+n.toFixed(digits)||0).toFixed(digits);return (plus&&+fixed>0?"+":"")+fixed+end[4];};
 const step=now=>{
  const t=Math.min(1,Math.max(0,now-began)/ms);
  if(t===1||!el.isConnected){el.textContent=to;return;}
  el.textContent=show(start+(amount(to)-start)*(1-(1-t)**3));
  requestAnimationFrame(step);
 };
 step(began);
 // OBS stops animation frames while a source is hidden.
 setTimeout(()=>{el.textContent=to;},ms+100);
}
const pop=(el,size,color,ms=550)=>el.animate([{transform:"none"},{transform:`scale(${size})`,color,offset:.25},{transform:"none"}],{duration:ms,easing:"ease-out"});
const directional=["MMR change","Current","Win rate","Current streak"];
function animateMetric(metric,from,delta){
 const label=metric.firstChild.textContent,el=metric.lastChild,to=el.textContent;
 const signed=directional.includes(label);
 if(!delta||(!signed&&delta<0))return;
 const color=signed?(delta>0?"var(--win)":"var(--loss)"):el.classList.contains("loss")?"var(--loss)":el.classList.contains("win")?"var(--win)":"var(--text)";
 roll(el,from,to);
 pop(el,1.12,color);
 metric.animate([{boxShadow:"inset 0 0 0 1px "+color},{boxShadow:"inset 0 0 0 1px transparent"}],{duration:600,easing:"ease-in"});
}
function animate(kind,was,now,old,next){
 if(!was||!old||next.motion===false||matchMedia("(prefers-reduced-motion: reduce)").matches)return;
 if(old.rank?.playlist!==next.rank?.playlist)return;
 // A session reset is not a loss. It moves the starting rating or clears the streak.
 const start=old.session?.startMmr;
 if(kind==="mmr"&&start!=null&&start!==next.session?.startMmr||kind==="streak"&&!next.session?.streak)return;
 const before=new Map([...was.querySelectorAll(".metric")].map(m=>[m.firstChild.textContent,m.lastChild.textContent]));
 for(const metric of now.querySelectorAll(".metric")){
  const label=metric.firstChild.textContent,to=metric.lastChild.textContent;
  let from=before.get(label);
  if(from==null)continue;
  if(from==="–"&&label==="MMR change")from="0";
  animateMetric(metric,from,kind==="streak"?next.session?.streak-old.session?.streak:amount(to)-amount(from));
 }
 if(kind==="rank"&&old.rank?.mmr!=null&&next.rank?.mmr!=null&&old.rank.mmr!==next.rank.mmr){
  const up=next.rank.mmr>old.rank.mmr,el=now.querySelector(".rank .value");
  roll(el,String(old.rank.mmr),el.textContent);
  pop(el,1.12,up?"var(--win)":"var(--loss)");
  if(up&&(old.rank.tier!==next.rank.tier||old.rank.division!==next.rank.division)){
   const tier=old.rank.tier!==next.rank.tier;
   now.querySelector(".rank img").animate([{transform:"scale(.6)",filter:"brightness(2.5)"},{transform:`scale(${tier?1.3:1.15})`,filter:"brightness(1.4)",offset:.4},{transform:"none",filter:"none"}],{duration:tier?900:600,easing:"ease-out"});
   pop(now.querySelector(".rank strong"),tier?1.15:1.08,"var(--text)",tier?900:600);
  }
 }
 if(kind==="history"){
  const count=newResults(old.history,next.history),tiles=[...now.querySelectorAll(".result")],boxes=tiles.map(t=>t.getBoundingClientRect());
  if(count)tiles.forEach((tile,i)=>{
   if(i<count){tile.animate([{transform:"scale(.3)",opacity:0},{transform:"scale(1.2)",opacity:1,offset:.6},{transform:"none"}],{duration:450,delay:120,easing:"ease-out",fill:"backwards"});return;}
   const a=boxes[i-count],b=boxes[i];
   tile.animate([{transform:`translate(${a.left-b.left}px,${a.top-b.top}px)`},{transform:"none"}],{duration:300,easing:"cubic-bezier(.2,0,0,1)"});
  });
 }
 const line=kind==="graph"&&now.querySelector("polyline");
 if(line&&extendsLine(old.graph?.points,next.graph?.points)){
  const total=line.getTotalLength(),n=line.points.numberOfItems,a=line.points.getItem(n-2),b=line.points.getItem(n-1);
  const added=old.graph?.points?.length>1?Math.hypot(b.x-a.x,b.y-a.y):total;
  line.animate([{strokeDasharray:`${total} ${total}`,strokeDashoffset:added},{strokeDasharray:`${total} ${total}`,strokeDashoffset:0}],{duration:600,easing:"ease-out"});
 }
 if(kind==="match"&&next.match?.active)for(const team of ["blue","orange"])if(next.match[team]>old.match?.[team])pop(now.querySelector(".score ."+team),1.6,"var(--text)",650);
 if(kind==="lobby"){
  const known=new Set((old.lobby||[]).map(p=>p.team+p.name));
  const joined=[...now.querySelectorAll(".roster-player")].filter(card=>!known.has((card.closest(".blue")?0:1)+card.querySelector(".roster-name").textContent));
  joined.forEach((card,i)=>card.animate([{transform:"translateX(-14px)",opacity:0},{transform:"none",opacity:1}],{duration:260,delay:i*45,easing:"ease-out",fill:"backwards"}));
 }
}
window.OmniStreaming={kinds,render,theme,animate,newResults,extendsLine};
if(document.body.dataset.live==="1"){
 const kind=q.get("widget")||"session",opts=Object.fromEntries(q);
 const url=new URL("../api/streaming",location.href);
 url.search=new URLSearchParams({widget:kind,token:q.get("token")||"",playlist:q.get("playlist")||"follow",hideNames:q.get("hideNames")||"0"}).toString();
 let last="",shown=null,pending=null,timer;
 const clear=()=>{last="";shown=null;document.body.replaceChildren();};
 const update=async()=>{
  if(pending||document.hidden)return;
  const controller=pending=new AbortController(),timeout=setTimeout(()=>controller.abort(),2500);
  try{
   const response=await fetch(url,{cache:"no-store",credentials:"omit",signal:controller.signal});
   if(!response.ok)throw Error("unavailable");
   const raw=await response.text();
   if(pending!==controller||raw===last)return;
   const data=JSON.parse(raw);
   theme(document.documentElement,data.theme,opts);
   document.documentElement.dataset.style=/^(minimal|neon|broadcast)$/.test(data.style)?data.style:"default";
   const was=document.body.firstElementChild,now=render(kind,data,opts);
   document.body.replaceChildren(now);
   last=raw;
   animate(kind,was,now,shown,data);
   shown=data;
  }catch{if(pending===controller)clear();}
  finally{clearTimeout(timeout);if(pending===controller)pending=null;}
 };
 const visibility=()=>{
  clearInterval(timer);
  if(document.hidden){
   pending?.abort();
   pending=null;
   clear();
  }else{
   update();
   timer=setInterval(update,750);
  }
 };
 document.addEventListener("visibilitychange",visibility);
 visibility();
}
})();
