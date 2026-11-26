/* Aura Orbit 5.3 — candidate same-origin adapter. NOT loaded by the offline preview.
 * Integration requires source verification and device acceptance. No automatic writes. */
const READ = new Set(['/api/ping','/api/status','/api/settings','/api/sensors','/api/history','/api/schedule','/api/graph','/api/graph/history','/api/export','/api/wifi','/api/mqtt','/api/ble']);
const PUT = new Map([['/api/settings','/api/settings'],['/api/schedule','/api/schedule'],['/api/mqtt','/api/mqtt'],['/api/ble/source','/api/ble'],['/api/ble/name','/api/ble']]);
const ACTION = new Set(['/api/wifi/scan','/api/reboot','/api/ap/enable','/api/factory-reset','/api/update/confirm']);
const pause = ms => new Promise(r=>setTimeout(r,ms));
export class TransportError extends Error { constructor(message,{status=0,uncertain=false}={}) {super(message);this.status=status;this.uncertain=uncertain;} }
export function createTransport({onStatus=()=>{},onFrame=()=>{},onConnection=()=>{},onError=()=>{},fetchImpl=globalThis.fetch?.bind(globalThis),WebSocketImpl=globalThis.WebSocket,location=globalThis.location}={}) {
  if (!location || location.protocol!=='http:' || !location.hostname) throw new Error('Use the same-origin HTTP UI served by the thermostat');
  let token='', ws=null, running=false, generation=0, reconnect=null, tick=null, lastFrame=0, lastGood=0, lastSync=0, lastAttempt=0, lastSeq=null,lastUptime=null, syncPending=null, commandBusy=false, ota=false, backoff=1000;
  const now=()=>performance.now();
  function setToken(value) { if(value && !/^[a-f0-9]{16}$/i.test(value)) throw new Error('Expected a 16-hex device token');token=value||''; }
  async function request(path,{method='GET',body,secret=false,response='json',timeout=7000,headers={}}={}) {
    if(secret&&!token)throw new TransportError('Access key required',{status:401});
    const c=new AbortController(),timer=setTimeout(()=>c.abort(),timeout); let sent=false;
    try{const h={...headers};if(secret)h['X-Auth-Token']=token;sent=true;
      const r=await fetchImpl(path,{method,body,headers:h,signal:c.signal,cache:'no-store',redirect:'error',credentials:'same-origin'});
      if(r.status===401){token='';throw new TransportError('Access denied; re-enter device token',{status:401})}
      if(!r.ok)throw new TransportError('HTTP '+r.status,{status:r.status,uncertain:secret&&r.status>=500&&path!=='/api/wifi/scan'});
      if(response==='text')return await r.text();return await r.json();
    }catch(e){if(e instanceof TransportError)throw e;throw new TransportError('Response unavailable or invalid',{uncertain:secret&&sent});}finally{clearTimeout(timer)}
  }
  const get=path=>{if(!READ.has(path))throw new Error('Not a safe read route');return request(path)};
  function assertConfirmed(confirmed){if(confirmed!==true)throw new Error('Explicit user confirmation required')}
  async function serialized(fn){if(commandBusy)throw new Error('Another command is in progress');commandBusy=true;try{return await fn()}finally{commandBusy=false}}
  async function put(path,body,{confirmed=false,matches}={}) {
    assertConfirmed(confirmed);if(!PUT.has(path))throw new Error('Unsupported write route');if(ota)throw new Error('OTA session active');
    const encoded=JSON.stringify(body);if(new TextEncoder().encode(encoded).length>1024)throw new Error('JSON exceeds device limit');
    return serialized(async()=>{const accepted=await request(path,{method:'PUT',body:encoded,secret:true,headers:{'Content-Type':'application/json'}});if(accepted?.accepted!==true)return {state:'unconfirmed',accepted};
      // Readback can fail after network reconfiguration; never retry the write.
      const net=path==='/api/settings'&&['ssid','password','hostname','staChannel'].some(k=>k in body),target=net?'/api/wifi':PUT.get(path);
      let readback=null;for(let i=0;i<3;i++){await pause(i?650:350);try{readback=await get(target);if(typeof matches==='function'&&matches(readback))return {state:'verified-readback',accepted,readback};}catch(e){if(net)break;}}
      return {state:'accepted-not-verified',accepted,readback};});
  }
  async function action(path,{confirmed=false}={}){assertConfirmed(confirmed);if(!ACTION.has(path))throw new Error('Unsupported action');if(ota&&path!=='/api/update/confirm')throw new Error('OTA session active');return serialized(async()=>{let r=await request(path,{method:'POST',secret:true});if(path==='/api/update/confirm'&&r?.ok&&r?.relayRestored){ota=false;start();}return r})}
  function emitConnection(){const age=lastGood?now()-lastGood:Infinity;onConnection({kind:!running?'paused':lastFrame&&now()-lastFrame<10000?'ws':age<15000?'poll':'offline',ageMs:age})}
  async function sync(){if(syncPending)return syncPending;const gen=generation;lastAttempt=now();syncPending=(async()=>{try{const s=await get('/api/status');if(gen!==generation||!running)return;if(!s||typeof s.mode!=='string'||typeof s.temperatureValid!=='boolean')throw Error('Invalid status');lastSync=now();lastGood=lastSync;onStatus(s);emitConnection();return s}catch(e){if(gen===generation&&running)onError(e)}})();try{return await syncPending}finally{syncPending=null}}
  function connect(gen){if(!running||gen!==generation||!WebSocketImpl)return;try{ws=new WebSocketImpl('ws://'+location.hostname+':81/')}catch(e){scheduleReconnect(gen);return}const socket=ws;socket.onmessage=ev=>{if(!running||gen!==generation||ws!==socket)return;let f;try{f=JSON.parse(ev.data)}catch{return}if(f?.snap||f?.refetch){void sync();return}if(!f||!Number.isFinite(f.seq)||!Number.isFinite(f.bt)||typeof f.tv!=='boolean'||typeof f.m!=='string'||typeof f.r!=='boolean')return;if(lastSeq!==null&&(f.seq<=lastSeq||f.bt<lastUptime)){void sync()}lastSeq=f.seq;lastUptime=f.bt;lastGood=lastFrame=now();backoff=1000;onFrame(f);emitConnection()};socket.onclose=()=>{if(ws===socket)ws=null;if(running&&gen===generation)scheduleReconnect(gen)};socket.onerror=()=>{socket.onerror=null;socket.close()};}
  function scheduleReconnect(gen){if(reconnect!==null)return;reconnect=setTimeout(()=>{reconnect=null;connect(gen)},backoff);backoff=Math.min(10000,backoff*2)}
  function stop(){running=false;generation++;clearTimeout(reconnect);clearInterval(tick);reconnect=null;tick=null;let old=ws;ws=null;if(old)old.close();lastFrame=0;lastGood=0;lastSync=0;lastSeq=null;lastUptime=null;emitConnection()}
  function start(){if(running||ota)return;running=true;let gen=++generation;backoff=1000;void sync();connect(gen);tick=setInterval(()=>{if(!running||gen!==generation)return;let t=now();if(t-lastAttempt>=5000&&(!lastSync||t-lastSync>30000||((!lastFrame||t-lastFrame>10000)&&t-lastSync>5000)))void sync();if(ws&&lastFrame&&t-lastFrame>15000)ws.close();emitConnection()},1000)}
  // Opening the firmware HTML form causes side effects. Never call during startup.
  async function prepareOTA({confirmed=false}={}){assertConfirmed(confirmed);if(!token)throw new TransportError('Access key required',{status:401});return serialized(async()=>{stop();ota=true;try{return await request('/update',{secret:true,response:'text'})}catch(e){if(e.status===401||e.status===403){ota=false;start()}throw e}})}
  // Exact raw/multipart selection and size are read from the firmware form after prepareOTA.
  // Caller must verify target profile and parse form as inert document, not execute returned scripts.
  async function uploadOTA(file,{confirmed=false,fs=false,upload,fssize,firmwareMin=300000,firmwareMax=1550000}={}){assertConfirmed(confirmed);if(!ota)throw new Error('Prepare OTA first');if(!file||!/\.bin$/i.test(file.name))throw new Error('Select a .bin image');if(fs?(!Number.isInteger(fssize)||file.size!==fssize):(file.size<firmwareMin||file.size>firmwareMax))throw new Error('Image size incompatible with target');if(!['raw','multipart'].includes(upload))throw new Error('Unknown firmware upload protocol');let body,headers={};if(upload==='raw'){body=file;headers={'Content-Type':'application/octet-stream','X-File-Name':file.name.replace(/[^\x20-\x7e]/g,'_')}}else{body=new FormData();body.append('firmware',file)}return serialized(()=>request('/api/update'+(fs?'?fs=1':''),{method:'POST',secret:true,body,headers,response:'text',timeout:180000}));}
  // Resume read-only observation after independently establishing upload completion; not an automatic lock release.
  function observeAfterOTA({confirmed=false}={}){assertConfirmed(confirmed);ota=false;start()}
  return {get,put,action,start,stop,setToken,forgetToken:()=>setToken(''),hasToken:()=>!!token,prepareOTA,uploadOTA,observeAfterOTA};
}
