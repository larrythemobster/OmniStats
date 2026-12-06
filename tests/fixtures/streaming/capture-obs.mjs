// Manual integration capture. Run against a disposable OBS instance only.
import fs from 'node:fs';
import path from 'node:path';
import crypto from 'node:crypto';
const [out,port,password] = process.argv.slice(2);
if(!out||!port||!password) throw new Error("usage: node capture-obs.mjs <fixture directory> <obs websocket port> <password>");
const base=fs.readFileSync(path.join(out,'fixture-url.txt'),'utf8').trim();
const sleep=ms=>new Promise(r=>setTimeout(r,ms));
const hash=s=>crypto.createHash('sha256').update(s).digest('base64');
const socket=new WebSocket('ws://127.0.0.1:'+port);
let seq=0;
const pending=new Map();
const ready=new Promise((resolve,reject)=>{
 const timer=setTimeout(()=>reject(Error('OBS handshake timeout')),15000);
 socket.addEventListener('error',()=>reject(Error('OBS websocket error')));
 socket.addEventListener('message',event=>{
  const {op,d}=JSON.parse(event.data);
  if(op===0){const a=d.authentication;const authentication=a?hash(hash(password+a.salt)+a.challenge):undefined;socket.send(JSON.stringify({op:1,d:{rpcVersion:1,authentication}}));}
  if(op===2){clearTimeout(timer);resolve();}
  if(op===7){const p=pending.get(d.requestId);if(!p)return;pending.delete(d.requestId);clearTimeout(p.timer);if(d.requestStatus.result)p.resolve(d.responseData||{});else p.reject(Error(d.requestType+': '+JSON.stringify(d.requestStatus)));}
 });
});
function request(requestType,requestData={}){return new Promise((resolve,reject)=>{
 const requestId=String(++seq);
 const timer=setTimeout(()=>{pending.delete(requestId);reject(Error(requestType+' timeout'));},15000);
 pending.set(requestId,{resolve,reject,timer});socket.send(JSON.stringify({op:6,d:{requestType,requestId,requestData}}));
});}
async function capture(sourceName,file,imageWidth,imageHeight){
 const {imageData}=await request('GetSourceScreenshot',{sourceName,imageFormat:'png',imageWidth,imageHeight});
 fs.writeFileSync(path.join(out,file),Buffer.from(imageData.split(',')[1],'base64'));
}
try{
 await ready;
 const version=await request('GetVersion');
 console.log('OBS',version.obsVersion,'websocket',version.obsWebSocketVersion);
 const scene='OmniStats Fixture Gallery '+Date.now();
 await request('CreateScene',{sceneName:scene});
 await request('SetCurrentProgramScene',{sceneName:scene});
 const video=await request('GetVideoSettings');
 if(video.baseWidth!==1920||video.baseHeight!==1080)await request('SetVideoSettings',{baseWidth:1920,baseHeight:1080,outputWidth:1920,outputHeight:1080});
 const defs=[
 ['rank',500,150,40,40],['mmr',500,150,580,40],['session',500,150,1120,40],
 ['history',500,120,40,230],['graph',500,260,580,230],['match',500,190,1120,230],
 ['lobby',500,500,40,410],['streak',500,150,580,540]];
 for(const [widget,width,height,positionX,positionY] of defs){
  const inputName=scene+' '+widget;
  const {sceneItemId}=await request('CreateInput',{sceneName:scene,inputName,inputKind:'browser_source',inputSettings:{url:base+'&widget='+widget+'&playlist=2v2&layout=vertical'.replace('vertical',widget==='lobby'?'vertical':'horizontal'),width,height,shutdown:false,restart_when_active:false,css:'body { background-color: rgba(0,0,0,0); margin: 0; overflow: hidden; }'},sceneItemEnabled:true});
  await request('SetSceneItemTransform',{sceneName:scene,sceneItemId,sceneItemTransform:{positionX,positionY}});
 }
 await sleep(6000);
 await capture(scene,'obs-gallery.png',1920,1080);
 for(const [widget,width,height] of defs)await capture(scene+' '+widget,'obs-'+widget+'.png',width,height);
 const initial=fs.readFileSync(path.join(out,'obs-session.png'));
 fs.writeFileSync(path.join(out,'fixture-refresh'),'refresh');
 await sleep(2500);
 await capture(scene+' session','obs-session-refreshed.png',500,150);
 const refreshed=fs.readFileSync(path.join(out,'obs-session-refreshed.png'));
 if(initial.equals(refreshed))throw Error('Live source did not refresh');
 await capture(scene+' match','obs-match-refreshed.png',500,190);
 await request('SetInputSettings',{inputName:scene+' session',inputSettings:{width:260,height:300,url:base+'&widget=session&size=20&opacity=0&bg=%23102030&text=%23FFDF80&accent=%2300A0FF'},overlay:true});
 await request('SetInputSettings',{inputName:scene+' lobby',inputSettings:{width:800,height:300,url:base+'&widget=lobby&playlist=2v2&layout=horizontal'},overlay:true});
 await sleep(4000);
 await capture(scene+' session','obs-session-narrow-custom.png',260,300);
 await capture(scene+' lobby','obs-lobby-horizontal.png',800,300);
 console.log('Captured all eight OBS sources, refresh, transparent custom colours and resized sources.');
}finally{socket.close();}
