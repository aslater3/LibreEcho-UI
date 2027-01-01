'use strict';
/* Drive the released integrations page for the Sendspin card. API responses
 * are fixtures: host browser-behaviour evidence only. */
const fs=require('fs'),vm=require('vm'),assert=require('assert');
function element(id) {
  return {id,value:'',checked:false,disabled:false,hidden:false,style:{},dataset:{},
    classList:{add(){},remove(){},toggle(){}},addEventListener(){},
    appendChild(){},querySelectorAll(){return [];},closest(){return null;},focus(){}};
}
const elements=new Map(),content=element('content'),visibility=new Set();
const index=fs.readFileSync('web/index.html','utf8');
const staticIds=new Set([...index.matchAll(/\bid="([^"]+)"/g)].map(x=>x[1]));
let html='',strictDOM=false;
/* Sub-panels write their own innerHTML; fold it into the page so assertions
   see what the owner sees. What it replaces is gone, elements included. */
function contentEnd(start){const tag=/<(\/?)div\b/g;tag.lastIndex=start;let depth=1;
  for(let m;(m=tag.exec(html));){depth+=m[1]?-1:1;if(!depth)return m.index;}
  throw Error('unclosed div');}
function subtree(id){const e=element(id);let inner='';Object.defineProperty(e,'innerHTML',{get:()=>inner,set:v=>{
  const at=html.indexOf('id="'+id+'"');
  if(at>=0){const start=html.indexOf('>',at)+1,end=contentEnd(start);
    for(const m of html.slice(start,end).matchAll(/\bid="([^"]+)"/g))elements.delete('#'+m[1]);
    html=html.slice(0,start)+v+html.slice(end);}
  inner=v;}});return e;}
const isDiv=id=>new RegExp('<div[^>]*\\bid="'+id+'"').test(html);
Object.defineProperty(content,'innerHTML',{get:()=>html,set:value=>{html=value;elements.clear();}});
globalThis.document={
  querySelector(s) {
    if(s==='#content')return content;
    if(strictDOM&&s.startsWith('#')&&!staticIds.has(s.slice(1))&&!html.includes('id="'+s.slice(1)+'"'))return null;
    if(!elements.has(s))elements.set(s,s.startsWith('#')&&isDiv(s.slice(1))?subtree(s.slice(1)):element(s));
    return elements.get(s);
  },
  querySelectorAll(){return [];},createElement:element,body:element('body'),activeElement:null,hidden:false,
  addEventListener(type,run){if(type==='visibilitychange')visibility.add(run);}
};
function pageHidden(hidden){document.hidden=hidden;for(const run of [...visibility])run();}
globalThis.window={addEventListener(){}};
globalThis.location={pathname:'/',hash:'',host:'fixture',hostname:'fixture',replace(){}};
globalThis.history={pushState(){},replaceState(){}};
function storage(){const m=new Map();return {getItem:k=>m.get(k)||null,setItem:(k,v)=>m.set(k,String(v)),removeItem:k=>m.delete(k),clear:()=>m.clear(),dump:()=>[...m.values()].join('|')};}
globalThis.localStorage=storage();globalThis.sessionStorage=storage();
globalThis.confirm=()=>false;globalThis.prompt=()=>'';
globalThis.fetch=()=>new Promise(()=>{});
const scripts=[...index.matchAll(/<script\s+src="(\/js\/[^"?]+)(?:\?[^" ]+)?"/g)].map(x=>x[1]);
for(const src of scripts)vm.runInThisContext(fs.readFileSync('web'+src,'utf8'),{filename:src});
strictDOM=true;
const state=vm.runInThisContext('state'),page=vm.runInThisContext('integrationsPage');
const timers=new Map();let timerId=0;
globalThis.setTimeout=(run,ms)=>{timers.set(++timerId,{run,ms});return timerId;};
globalThis.clearTimeout=id=>{timers.delete(id);};
let clock=0;
Object.defineProperty(globalThis,'performance',{value:{now:()=>clock},configurable:true});
globalThis.render=async()=>{};
let copied=null;globalThis.copyTextCompat=async text=>{copied=text;};
let toasts=[];globalThis.toast=(m,bad)=>toasts.push({m,bad});vm.runInThisContext('toast=globalThis.toast');
const TOKEN='SP:TESTTOKEN&<"x">';
let integration,status,requests,refuse=null,delay=0,held=null,heldSave=null;
globalThis.api=async(path,options={})=>{
  const method=options.method||'GET';
  requests.push({path,method});
  if(path==='/integrations')return {items:[integration]};
  if(path==='/voice-pipeline')return {mode:'local',stt:{},tts:{}};
  if(path==='/home-assistant'||path==='/privacy'||path==='/assistant'||path==='/live')return {};
  if(path==='/sendspin'){const answer=status;clock+=delay;if(held)await held;if(answer instanceof Error)throw answer;return answer;}
  if(path==='/sendspin/pairing'&&method==='POST')return {pairing_token:TOKEN};
  if(path==='/sendspin/unpair'&&method==='POST')return {reset:true};
  if(path==='/sendspin/soft-sync'&&method==='PUT'){
    if(heldSave)await heldSave;
    if(refuse)throw refuse;
    requests[requests.length-1].body=JSON.parse(options.body);
    return {soft_sync:JSON.parse(options.body).method};
  }
  if(path==='/sendspin/unpaired-access'&&method==='PUT'&&heldSave)await heldSave;
  if(path==='/sendspin/unpaired-access'&&method==='PUT')return {unpaired_access:JSON.parse(options.body).enabled};
  if(path.startsWith('/integrations/')||path==='/home-location')return {};
  throw Error('Unexpected API path '+path);
};
async function show(i,s){integration=i;status=s;requests=[];toasts=[];timers.clear();state.page='Integrations';state.busy=false;await page();}
const posts=()=>requests.filter(r=>r.path==='/sendspin/pairing');
(async()=>{
  // Disabled: listed with its toggle, no player detail, no status request.
  await show({id:'sendspin',name:'Sendspin (Music Assistant)',enabled:false,installed:true},null);
  assert(html.includes('Sendspin (Music Assistant)')&&html.includes('id="int-sendspin"'));
  assert(html.includes('Music Assistant')&&!html.includes('sendspin-detail'));
  assert.equal(requests.filter(r=>r.path==='/sendspin').length,0);

  // Not installed: no toggle, no detail.
  await show({id:'sendspin',name:'Sendspin (Music Assistant)',enabled:false,installed:false},null);
  assert(!html.includes('id="int-sendspin"')&&html.includes('Not installed in this image'));

  // Enabled and connected: status shown, server name escaped, no token yet.
  const connected={installed:true,enabled:true,running:true,state:'connected',listening:true,discoverable:true,
    connected:true,paired:true,streaming:false,time_synced:true,volume:40,muted:false,server:'Hall <b>MA</b>'};
  await show({id:'sendspin',name:'Sendspin (Music Assistant)',enabled:true,installed:true},connected);
  assert(html.includes('Connected to Hall &lt;b&gt;MA&lt;/b&gt;'),'server name not escaped');
  assert(!html.includes('<b>MA</b>'));
  assert(html.includes('id="sendspin-pair"')&&!html.includes('TESTTOKEN'));
  assert.equal(posts().length,0,'token fetched without the owner asking');

  // Show token: one POST, escaped into a read-only field, never stored.
  await document.querySelector('#sendspin-pair').onclick();
  assert.equal(posts().length,1);
  assert(html.includes('id="sendspin-token-value" readonly')&&html.includes('SP:TESTTOKEN&amp;&lt;&quot;x&quot;&gt;'));
  assert(!localStorage.dump().includes('TESTTOKEN')&&!sessionStorage.dump().includes('TESTTOKEN'));
  assert(!JSON.stringify(state).includes('TESTTOKEN'));
  document.querySelector('#sendspin-token-hide').onclick();
  assert(!html.includes('TESTTOKEN'),'Hide left the token on the page');

  // Forget paired servers: only after the owner confirms, then reported.
  const unpairs=()=>requests.filter(r=>r.path==='/sendspin/unpair');
  assert(html.includes('id="sendspin-unpair"'));
  let asked='';
  globalThis.confirm=m=>{asked=m;return false;};
  await document.querySelector('#sendspin-unpair').onclick();
  assert(asked.includes('pair')&&unpairs().length===0,'unpair sent without confirmation');
  globalThis.confirm=()=>true;
  await document.querySelector('#sendspin-unpair').onclick();
  assert.equal(unpairs().length,1);
  assert(toasts.some(t=>!t.bad&&/forgot|forgotten/i.test(t.m)),'unpair not reported');
  globalThis.confirm=()=>false;

  // Play without pairing: off by default, confirmed before it is turned on,
  // sent as a PUT with the owner's choice, and reflected from status.
  assert(html.includes('id="sendspin-unpaired"')&&!/id="sendspin-unpaired"[^>]*checked/.test(html),'switch not off by default');
  const unpaired=()=>requests.filter(r=>r.path==='/sendspin/unpaired-access');
  let asked2='';
  globalThis.confirm=m=>{asked2=m;return false;};
  const box={checked:true};
  await setSendspinUnpaired({target:box});
  assert(asked2.includes('without pairing')&&unpaired().length===0&&box.checked===false,'enable not confirmed');
  globalThis.confirm=()=>true;
  await setSendspinUnpaired({target:{checked:true}});
  assert.equal(unpaired().length,1);
  assert.equal(unpaired()[0].method,'PUT');
  await setSendspinUnpaired({target:{checked:false}});
  assert.equal(unpaired().length,2);
  assert(toasts.some(t=>!t.bad&&/Play without pairing is off/.test(t.m)),'disable not reported');
  globalThis.confirm=()=>false;

  // Playback sync: offered only while the player has two methods to choose from.
  window.LeI18n.set('en');
  const card=s=>show({id:'sendspin',name:'Sendspin (Music Assistant)',enabled:true,installed:true},s);
  const both={...connected,soft_sync:'continuous',soft_sync_methods:['continuous','whole_frame']};
  const picker=()=>(/<select id="sendspin-soft-sync"[\s\S]*?<\/select>/.exec(html)||[''])[0];
  const options=()=>[...picker().matchAll(/<option value="([^"]*)"([^>]*)>([^<]*)<\/option>/g)].map(m=>({value:m[1],selected:/\bselected\b/.test(m[2]),text:m[3]}));
  const HINT='Applies once playback restarts. In a stereo pair, set both speakers the same.';
  for(const s of [connected,{...connected,soft_sync:null,soft_sync_methods:null},
                  {...connected,soft_sync:'continuous',soft_sync_methods:['continuous']},
                  {...connected,soft_sync:'whole_frame',soft_sync_methods:['whole_frame']},
                  {...connected,soft_sync:'whole_frame',soft_sync_methods:null}]) {
    await card(s);
    assert(html.includes('id="sendspin-pair"')&&!picker()&&!html.includes(HINT),'choice shown for '+JSON.stringify(s.soft_sync_methods));
  }
  await card(both);
  assert.deepEqual(options(),[{value:'continuous',selected:true,text:'Continuous (recommended)'},{value:'whole_frame',selected:false,text:'Low CPU'}]);
  assert(html.includes('<span>Playback sync</span>')&&html.includes(HINT));
  await card({...both,soft_sync:'whole_frame'});
  assert.deepEqual(options().map(o=>o.selected),[false,true]);

  // A choice is sent as a PUT. After an error the card shows what the player really uses.
  const saves=()=>requests.filter(r=>r.path==='/sendspin/soft-sync');
  const looks=()=>requests.filter(r=>r.path==='/sendspin').length;
  const chosen=()=>(options().find(o=>o.selected)||{}).value;
  const choose=async method=>{const select=document.querySelector('#sendspin-soft-sync');select.value=method;await select.onchange({target:select});};
  await card(both);
  assert.equal(saves().length,0,'choice sent without the owner asking');
  refuse=Error('The soft sync method could not be changed');
  await choose('whole_frame');
  assert.equal(looks(),2,'the card does not ask what applies now');
  assert.equal(chosen(),'continuous','refused choice stayed selected');
  assert(toasts.some(t=>t.bad&&t.m==='The soft sync method could not be changed'),'refusal not reported');
  refuse=Error('saved, but not confirmed');
  status={...both,soft_sync:'whole_frame'};
  await choose('whole_frame');
  assert.equal(chosen(),'whole_frame','the card does not show what the player took after all');
  refuse=null;toasts=[];
  await choose('continuous');
  assert.equal(saves().length,3);
  assert.deepEqual([saves()[2].method,saves()[2].body],['PUT',{method:'continuous'}]);
  assert(toasts.length===1&&!toasts[0].bad,'saved choice not reported');

  // An unreadable choice selects neither method, and the owner can make a new one.
  await card({...both,soft_sync:null});
  assert.deepEqual(options().map(o=>[o.value,o.selected]),[['',true],['continuous',false],['whole_frame',false]]);
  await choose('continuous');
  assert.deepEqual(saves().map(r=>r.body),[{method:'continuous'}]);

  // The player starts anew after these two, and only then names its methods: the
  // card looks again until it has.
  const starting={...both,state:'starting',listening:false,connected:false,soft_sync_methods:null};
  const tick=async()=>{const due=[...timers.values()];timers.clear();clock+=Math.max(0,...due.map(t=>t.ms));for(const t of due)await t.run();};
  const untilQuiet=async()=>{let rounds=0;while(timers.size){await tick();assert(++rounds<100,'looks for ever');}return rounds;};
  globalThis.confirm=()=>true;
  for(const change of [()=>setSendspinUnpaired({target:{checked:true}}),()=>document.querySelector('#sendspin-unpair').onclick()]) {
    await card(both);
    status=starting;
    await change();
    assert(html.includes('Starting the player')&&!picker());
    assert.equal(timers.size,1,'the card does not look again');
    await tick();
    assert(html.includes('Starting the player')&&timers.size===1);
    status=both;
    await tick();
    assert(html.includes('Connected to Hall')&&picker(),'the choice did not come back');
    assert.equal(timers.size,0,'still looking after the start');
  }
  globalThis.confirm=()=>false;
  // Not for ever, and not once the owner has left the page or it was drawn anew.
  await card(starting);
  let began=clock;
  assert.equal(await untilQuiet(),looks()-1);
  assert(clock-began>=20000&&clock-began<=30000,'gave up after '+(clock-began)+' ms');
  await card(starting);
  state.page='Overview';
  await tick();
  assert.equal(looks(),1,'asked for the status of a card that is gone');
  assert.equal(timers.size,0);
  await card(starting);
  state.renderGeneration=(state.renderGeneration||0)+1;
  await tick();
  assert.equal(looks(),1,'an earlier drawing of the page still asks');
  assert.equal(timers.size,0);

  // A token the owner asked for stays through the looks, and only until Hide.
  const token=()=>html.includes('id="sendspin-token-value"')&&html.includes('SP:TESTTOKEN');
  const click=id=>document.querySelector(id).onclick();
  globalThis.confirm=()=>true;
  await card(both);
  status=starting;
  await click('#sendspin-unpair');
  await click('#sendspin-pair');
  await tick();
  assert(token(),'a look took the token away');
  status=both;
  await tick();
  assert(html.includes('Connected to Hall')&&picker());
  assert(token(),'the card took the token away once the player ran');
  await click('#sendspin-token-copy');
  assert.equal(copied,TOKEN);
  assert(!JSON.stringify(state).includes('TESTTOKEN')&&!localStorage.dump().includes('TESTTOKEN')&&!sessionStorage.dump().includes('TESTTOKEN'));
  await click('#sendspin-token-hide');
  status=starting;
  await setSendspinUnpaired({target:{checked:true}});
  await tick();
  status=both;
  await tick();
  assert(picker()&&!html.includes('TESTTOKEN'),'the token came back after Hide');
  // It ends with the pairings it belongs to.
  await click('#sendspin-pair');
  assert(token());
  await click('#sendspin-unpair');
  assert(!html.includes('TESTTOKEN'),'the token of the forgotten pairings is still shown');

  // A failed look leaves the card as it is, and the next one is due as usual.
  const offline=TypeError('Failed to fetch');
  await card(both);
  status=starting;
  await setSendspinUnpaired({target:{checked:true}});
  status=offline;
  await tick();
  assert(html.includes('Starting the player')&&html.includes('id="sendspin-pair"'),'a failed look took the card away');
  assert.equal(timers.size,1,'one failed look and the card gives up');
  status=both;
  await tick();
  assert(html.includes('Connected to Hall')&&picker(),'the choice did not come back');
  assert.equal(timers.size,0);
  // The same when the first look after the change is the one that fails.
  status=offline;
  await setSendspinUnpaired({target:{checked:false}});
  assert(html.includes('Connected to Hall')&&timers.size===1);
  status=starting;
  await tick();
  assert(html.includes('Starting the player')&&!picker(),'the card does not say that the player starts');
  status={...starting,unpaired_access:true};
  await setSendspinUnpaired({target:{checked:true}});
  assert(html.includes('class="sound-row on"'),'the change is not drawn while the player starts');
  // It does not try for ever, and then says why the card may be out of date.
  status=offline;toasts=[];
  await untilQuiet();
  assert(html.includes('Starting the player'));
  assert.deepEqual(toasts,[{m:'Failed to fetch',bad:true}]);

  // When neither the change nor the look gets through, the list shows what the device named last.
  const selected=()=>document.querySelector('#sendspin-soft-sync').value;
  await card(both);
  refuse=offline;status=offline;
  await choose('whole_frame');
  assert(picker(),'a failed look took the card away');
  assert.equal(selected(),'continuous','the list shows a choice the device never confirmed');
  status={...both,soft_sync:'whole_frame'};
  await tick();
  assert.equal(chosen(),'whole_frame');
  assert.equal(timers.size,0);
  refuse=null;
  await choose('continuous');
  refuse=offline;status=offline;
  await choose('whole_frame');
  assert.equal(selected(),'continuous','the list forgot the choice saved before');
  refuse=null;

  // An answer from before a saved choice does not bring the earlier one back,
  // whether it arrives after the choice was saved or while that is under way.
  const hold=()=>{let release;return [new Promise(done=>{release=done;}),release];};
  const askAgain=async()=>{await card(both);refuse=status=offline;await choose('whole_frame');refuse=null;status=both;};
  let answerNow,saveNow;
  await askAgain();
  [held,answerNow]=hold();
  let early=tick();
  held=null;status={...both,soft_sync:'whole_frame'};
  await choose('whole_frame');
  answerNow();
  await early;
  assert.equal(chosen(),'whole_frame','an earlier answer brought the old choice back');
  assert.equal(timers.size,0);
  await askAgain();
  [held,answerNow]=hold();[heldSave,saveNow]=hold();
  early=tick();
  held=null;
  const saving=choose('whole_frame');
  answerNow();
  await early;
  saveNow();
  await saving;
  heldSave=null;
  assert.equal(selected(),'whole_frame','a card drawn while saving shows the old choice');
  // Of two quick choices the later one stays, in whichever order the answers come.
  for(const swapped of [false,true]) {
    await card(both);
    [heldSave,saveNow]=hold();
    const earlier=choose('whole_frame'),finishEarlier=saveNow;
    [heldSave,saveNow]=hold();
    const later=choose('continuous'),finishLater=saveNow;
    heldSave=null;
    if(swapped){finishLater();await later;}
    finishEarlier();
    await earlier;
    assert.equal(selected(),'continuous','the answer to the earlier choice took the later one away');
    finishLater();
    await later;
    assert.equal(selected(),'continuous');
  }
  // Nor does the error of the earlier one, and the list goes back to it when the later one fails.
  await card(both);
  [heldSave,saveNow]=hold();
  const refused=choose('whole_frame'),finishRefused=saveNow;
  [heldSave,saveNow]=hold();
  const taken=choose('continuous');
  heldSave=null;refuse=Error('The soft sync method could not be changed');
  finishRefused();
  await refused;
  refuse=null;
  assert.equal(selected(),'continuous','the error of the earlier choice took the later one away');
  saveNow();
  await taken;
  await card(both);
  [heldSave,saveNow]=hold();
  const stored=choose('whole_frame'),finishStored=saveNow;
  [heldSave,saveNow]=hold();
  const lost=choose('continuous');
  heldSave=null;
  finishStored();
  await stored;
  refuse=status=offline;
  saveNow();
  await lost;
  assert.equal(selected(),'whole_frame','the list does not go back to the choice that was saved');
  refuse=null;
  // The earlier one may also be saved only after the later one failed, whether or not the card was drawn again.
  for(const answer of [offline,both]) {
    await card(both);
    [heldSave,saveNow]=hold();
    const slower=choose('whole_frame'),finishSlower=saveNow;
    heldSave=null;refuse=Error('The soft sync method could not be changed');status=answer;
    await choose('continuous');
    refuse=null;
    finishSlower();
    await slower;
    assert.equal(selected(),'whole_frame','the list does not show the choice saved last');
  }
  // Otherwise the list stays the one the owner is using, with the keyboard focus on it.
  await card(both);
  const list=document.querySelector('#sendspin-soft-sync');
  await choose('whole_frame');
  assert(document.querySelector('#sendspin-soft-sync')===list&&looks()===1,'the list is drawn again after every choice');

  // An answer that takes long holds up every other request to the device: no look
  // follows it, whether it is the player or its supervisor that hangs.
  for(const [first,later,answer] of [[5000,5000,starting],[0,5000,starting],[0,1500,starting],[0,5000,Error('Sendspin status is unavailable')]]) {
    delay=first;
    await card(starting);
    delay=later;status=answer;
    await untilQuiet();
    assert.equal(looks(),first?1:2,'a hanging player is asked again');
    assert(html.includes('Starting the player'));
  }
  // A first answer that is slow for another reason does not end the looks.
  delay=3000;
  await card(starting);
  assert.equal(timers.size,1,'the card gives up on a player that did not hang');
  delay=0;status=both;
  await tick();
  assert(html.includes('Connected to Hall')&&picker(),'the choice did not come back');
  // Unless the page was hidden meanwhile: the browser may have held the answer back,
  // so the card looks once more. The same after a page held back until the request
  // had failed, and no more than once even while the page stays hidden.
  for(const [answer,stays] of [[starting,false],[offline,false],[starting,true]]) {
    delay=0;
    await card(starting);
    status=answer;
    [held,answerNow]=hold();
    const paused=tick();
    held=null;
    pageHidden(true);
    clock+=60000;
    if(!stays)pageHidden(false);
    answerNow();
    await paused;
    assert.equal(timers.size,1,'the card does not look again after the pause');
    status=starting;delay=5000;
    await untilQuiet();
    assert.equal(looks(),3,'more than one last look');
    pageHidden(false);
  }
  assert.equal(visibility.size,1,'every look adds a listener of its own');
  // Nor do they go on for ever without the network while the page stays hidden.
  delay=0;
  await card(starting);
  pageHidden(true);
  delay=3000;status=offline;
  began=clock;
  await untilQuiet();
  assert(clock-began<=40000,'looked for '+(clock-began)+' ms in a hidden page');
  pageHidden(false);
  // Without any answer the device was not held up, so the looks go on, also after
  // one that failed while the page was hidden.
  delay=0;
  await card(starting);
  pageHidden(true);
  delay=3000;status=offline;
  await tick();
  pageHidden(false);
  delay=0;
  await tick();
  assert.equal(timers.size,1,'gave up after a look that failed in a hidden page');
  delay=0;
  await card(starting);
  delay=3000;status=offline;
  await tick();
  await tick();
  assert.equal(timers.size,1,'gave up on a short loss of the network');
  // No look starts later than 30 s after the first one, however long they take.
  delay=900;
  began=clock;
  await card(starting);
  await untilQuiet();
  assert(clock-delay-began<=30000,'last look after '+(clock-delay-began)+' ms');
  delay=0;
  // A page the browser held back for longer looks once more when it goes on.
  for(const [answer,text] of [[both,'Connected to Hall'],[starting,'Starting the player']]) {
    await card(starting);
    status=answer;
    clock+=60000;
    await tick();
    assert(html.includes(text),'the card does not say what applies after the pause');
    assert.equal(looks(),2);
    assert.equal(timers.size,0,'still looking after the last look');
  }
  // A look still under way when the owner changes something does not go on beside the new ones.
  await card(starting);
  [held,answerNow]=hold();
  early=tick();
  held=null;
  await setSendspinUnpaired({target:{checked:true}});
  answerNow();
  await early;
  assert.equal(timers.size,1,'two rows of looks at once');
  // An answer from before the switch was used does not put it back when no later one comes.
  await card(starting);
  status=both;
  [held,answerNow]=hold();[heldSave,saveNow]=hold();
  early=tick();
  held=null;
  const before=document.querySelector('#sendspin-unpaired');
  before.checked=true;
  const switching=before.onchange({target:before});
  answerNow();
  await early;
  status=offline;
  saveNow();
  await switching;
  heldSave=null;
  const after=document.querySelector('#sendspin-unpaired');
  assert(after!==before&&after.checked,'the switch shows the state from before');
  globalThis.confirm=()=>false;

  // German.
  window.LeI18n.set('de');
  await card(both);
  assert.deepEqual(options().map(o=>o.text),['Stufenlos (empfohlen)','Sparsam']);
  assert(html.includes('<span>Gleichlauf</span>')&&html.includes('Gilt, sobald die Wiedergabe neu startet. Bei einem Stereo-Paar beide Lautsprecher gleich einstellen.'));
  window.LeI18n.set('en');

  // Other states.
  for(const [s,text] of [[{...connected,state:'waiting',connected:false,server:null},'Waiting for Music Assistant'],
                         [{...connected,state:'playing',streaming:true},'Playing from Hall'],
                         [{...connected,state:'starting',connected:false},'Starting the player'],
                         [{...connected,paired:false},'(not paired yet)']]) {
    await show({id:'sendspin',name:'Sendspin (Music Assistant)',enabled:true,installed:true},s);
    assert(html.includes(text),'missing state text '+text);
  }
  // Status failure is reported, not thrown.
  await show({id:'sendspin',name:'Sendspin (Music Assistant)',enabled:true,installed:true},Error('Sendspin status is unavailable'));
  assert(html.includes('Sendspin status is unavailable'));
  console.log('test_sendspin_ui: Sendspin integration card PASS');
})().catch(e=>{console.error(e);process.exit(1);});
