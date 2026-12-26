// Exercise the installed Windows launcher in isolated WebView2 profiles.
import {execFile, spawn} from 'node:child_process';
import {promisify} from 'node:util';
import fs from 'node:fs/promises';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import {fileURLToPath} from 'node:url';
import assert from 'node:assert/strict';
import {crc32} from 'node:zlib';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const exe = path.resolve(process.argv.slice(2).find(arg => arg !== '--direct') ||
  path.join(root, 'work/tools/FagriShotLauncher.exe'));
const direct = process.argv.includes('--direct');
const work = path.join(root, 'work/launcher');
await fs.mkdir(work,{recursive:true});
const run = await fs.mkdtemp(path.join(work,'ui-'));
const local = path.join(run,'LocalAppData');
const settingsFile = path.join(local,'FagriShot/settings/launcher.json');
const version = JSON.parse(await fs.readFile(path.join(root,'launcher/src-tauri/tauri.conf.json'),'utf8')).version;
const passed = [];
const sleep = ms => new Promise(resolve => setTimeout(resolve,ms));
const exists = file => fs.access(file).then(()=>true,()=>false);
const powershell = (...args) => promisify(execFile)('powershell.exe',['-NoProfile',...args],{windowsHide:true,timeout:35000});
// Whether the window of a launcher is shown, hidden or gone. With close, its X is pressed first.
const launcherWindow = async (pid,close=false) => (await powershell('-File',path.join(root,'tests/launcher/launcher_window.ps1'),'-LauncherPid',String(pid),...(close?['-Close']:[]))).stdout.trim();

async function session(binary,args,profile,data,check) {
  const portProbe = net.createServer();
  await new Promise(resolve => portProbe.listen(0,'127.0.0.1',resolve));
  const port = portProbe.address().port;
  await new Promise(resolve => portProbe.close(resolve));
  const app = spawn(binary,args,{windowsHide:true,env:{...process.env,LOCALAPPDATA:data,
    WEBVIEW2_USER_DATA_FOLDER:profile, WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS:'--remote-debugging-port='+port}});
  async function until(f,label) {
    let last;
    const timeout = Date.now()+65000;
    while (Date.now() < timeout) {
      if (app.exitCode !== null) throw Error('Launcher exited with '+app.exitCode);
      try { const value=await f(); if (value) return value; } catch (error) { last=error; }
      await sleep(150);
    }
    throw Error('Timed out waiting for '+label+' '+(last||''));
  }
  let ws;
  try {
    const target = await until(async()=> (await (await fetch('http://127.0.0.1:'+port+'/json/list')).json())
      .find(p=>p.type==='page' && p.url.includes('tauri.localhost')),'launcher page');
    ws = new WebSocket(target.webSocketDebuggerUrl);
    await new Promise((resolve,reject)=>{ws.onopen=resolve;ws.onerror=reject;});
    let next=0;
    const calls=new Map();
    ws.onmessage=e=>{
      const m=JSON.parse(e.data);
      const pending=calls.get(m.id);
      if (pending) { calls.delete(m.id); m.error?pending.reject(Error(m.error.message)):pending.resolve(m.result); }
    };
    const cdp=(method,params={})=>new Promise((resolve,reject)=>{
      const id=++next; calls.set(id,{resolve,reject}); ws.send(JSON.stringify({id,method,params}));
    });
    const evaluate=async expression=>{
      const r=await cdp('Runtime.evaluate',{expression,returnByValue:true});
      if (r.exceptionDetails) throw Error(r.exceptionDetails.text);
      return r.result.value;
    };
    const wait=(expr,label)=>until(()=>evaluate(expr),label);
    const click=selector=>evaluate('document.querySelector('+JSON.stringify(selector)+').click()');
    const input=(id,value)=>evaluate('var field=document.getElementById('+JSON.stringify(id)+');field.value='+
      JSON.stringify(value)+';field.dispatchEvent(new Event("input"))');
    // The first start out of a new folder is slow: the address is known before the page is there.
    await wait("location.hostname==='tauri.localhost' && document.readyState==='complete'",'the page');
    await check({evaluate,wait,until,click,input,cdp,app,pid:app.pid});
  } finally {
    ws?.close();
    app.kill();
  }
}

// Read first-open state directly from the supplied installation with an empty player profile.
await session(exe,[],path.join(run,'first-webview'),local,async({evaluate,wait,cdp})=>{
  await evaluate("localStorage.setItem('language','en')");
  await wait("!document.querySelector('[data-pick=ExeFS]').disabled && document.querySelector('aside [data-version]').textContent==="+JSON.stringify(version),'first launch');
  assert.equal(await evaluate("document.querySelector('#title').textContent"),'Game setup');
  assert.equal(await evaluate("document.querySelector('#romfs').value+document.querySelector('#exefs').value"),'');
  assert.equal(await evaluate("!document.querySelector('[data-pick=RomFS]').disabled && document.querySelector('#build-code').disabled && document.querySelector('#play').disabled"),true);
  assert.equal(await evaluate("document.querySelector('#input-state').textContent"),'Choose both folders');
  await fs.writeFile(path.join(run,'first-open.png'),Buffer.from((await cdp('Page.captureScreenshot')).data,'base64'));
  passed.push('fresh player profile opens Game setup with empty inputs, two available folder pickers, Build and Play disabled');
});
// Keep synthetic selections, the built game receipt and repair checks isolated from the supplied player.
const packaged=await exists(path.join(path.dirname(exe),'player-package.json'));
const installed=packaged ? path.dirname(exe) : root;
const isolated=path.join(run,'real-cli'), isolatedExe=path.join(isolated,'FagriShotLauncher.exe');
for (const sub of ['scripts','compatibility',...(packaged ? [] : ['recomp/games/fefw'])])
  await fs.mkdir(path.join(isolated,sub),{recursive:true});
await fs.copyFile(exe,isolatedExe);
await fs.cp(path.join(installed,'fagrishot'),path.join(isolated,'fagrishot'),{recursive:true});
for (const file of ['compatibility/supported.json','scripts/fagrishot.py',packaged?'player-package.json':'recomp/games/fefw/config.py'])
  await fs.copyFile(path.join(installed,file),path.join(isolated,file));
if (packaged) {
  await fs.symlink(path.join(installed,'tools'),path.join(isolated,'tools'),'junction');
  await fs.copyFile(path.join(installed,'fefw_rt.dll'),path.join(isolated,'fefw_rt.dll'));
}
else if (await exists(path.join(installed,'tools/.venv/Scripts/python.exe'))) {
  await fs.mkdir(path.join(isolated,'tools'),{recursive:true});
  await fs.symlink(path.join(installed,'tools/.venv'),path.join(isolated,'tools/.venv'),'junction');
}
await fs.mkdir(path.join(isolated,'fonts'),{recursive:true});
await fs.copyFile(path.join(installed,packaged?'fonts/DejaVuSans.ttf':'runtime/assets/fonts/DejaVuSans.ttf'),path.join(isolated,'fonts/DejaVuSans.ttf'));

const adjacentProfile=path.join(run,'adjacent-profile');
for (const kind of ['exefs','romfs']) await fs.mkdir(path.join(isolated,kind));
for (const entry of ['main','main.npdm']) await fs.writeFile(path.join(isolated,'exefs',entry),'fixture');
await session(isolatedExe,[],path.join(run,'adjacent-webview'),adjacentProfile,async({evaluate,wait})=>{
  await wait("document.querySelector('#input-state').textContent==='Detected beside launcher'",'automatic folder detection');
  assert.equal(await evaluate("document.querySelector('#exefs').value"),path.join(isolated,'exefs'));
  assert.equal(await evaluate("document.querySelector('#romfs').value"),path.join(isolated,'romfs'));
  assert.equal(await evaluate("document.querySelector('#build-code').disabled"),false);
});
passed.push('folders beside the launcher populate automatically and enable the first build');

if (packaged) {
  const managed=path.join(adjacentProfile,'FagriShot/build/game');
  await fs.mkdir(managed,{recursive:true});
  const copy=path.join(managed,'FagriShotLauncher.exe'), locator=path.join(managed,'player-root.txt');
  await fs.copyFile(isolatedExe,copy);
  const options={env:{...process.env,LOCALAPPDATA:adjacentProfile},windowsHide:true};
  await assert.rejects(promisify(execFile)(copy,['status','--json'],options),
    e=>e.code===2 && e.stderr.includes('extracted player folder'));
  await fs.writeFile(locator,isolated);
  const response=await promisify(execFile)(copy,['status','--json'],options);
  assert.equal(JSON.parse(response.stdout).exefs,path.join(isolated,'exefs'));
  passed.push('the persistent game launcher reconnects to its player and explains how to recover a missing location');
}

await fs.mkdir(path.dirname(settingsFile),{recursive:true});
await fs.writeFile(settingsFile,JSON.stringify({schema:42}));
await session(isolatedExe,direct?['--play-game']:[],path.join(run,'webview'),local,async({evaluate,wait,until,click,input,cdp,pid})=>{
  await wait("document.querySelector('#retry')?.hidden === false",'unreadable settings recovery');
  assert.equal(await evaluate("document.querySelector('#build-code').disabled && document.querySelector('#play').disabled"),true);
  if (direct) {
    await wait("!document.querySelector('#direct-play-error').hidden && document.querySelector('#play-diagnostic').textContent.includes('Unsupported settings version')",'direct Play diagnostic');
    passed.push('failed direct Play opens setup with CLI diagnostic');
  }
  await fs.writeFile(settingsFile,'{');
  await click('#retry');
  await wait("!document.querySelector('#settings-warning').hidden && !document.querySelector('[data-pick=ExeFS]').disabled",'repairable settings');
  assert.match(await evaluate("document.querySelector('#settings-warning').textContent"),/^Could not read the saved folder locations/);
  await click('#language');
  assert.match(await evaluate("document.querySelector('#settings-warning').textContent"),/^تعذّرت قراءة مكان المجلدين/);
  await click('#language');
  // Loading the page again would lose the Cancel button of what is running. Text fields keep their menu.
  assert.deepEqual(await evaluate(`[[document.body,new KeyboardEvent('keydown',{key:'F5',bubbles:true,cancelable:true})],
    [document.body,new KeyboardEvent('keydown',{key:'r',code:'KeyR',ctrlKey:true,bubbles:true,cancelable:true})],
    [document.body,new MouseEvent('contextmenu',{bubbles:true,cancelable:true})],
    [document.querySelector('#exefs'),new MouseEvent('contextmenu',{bubbles:true,cancelable:true})]].map(([on,event])=>on.dispatchEvent(event))`),[false,false,false,true]);
  passed.push('warnings follow the language', 'the page cannot be loaded again by accident');
  await wait("!document.querySelector('#arabic-text').disabled && document.querySelector('#arabic-coverage').textContent === 'Play with Arabic text throughout the game (Experimental feature)'",'Arabic preview description');
  const arabicPreference=path.join(path.dirname(settingsFile),'arabic.json');
  await click('#arabic-text');
  await wait("document.querySelector('#arabic-text').checked && !document.querySelector('#arabic-text').disabled",'Arabic preview enabled');
  assert.equal(JSON.parse(await fs.readFile(arabicPreference,'utf8')).enabled,true);
  await click('#arabic-text');
  await wait("!document.querySelector('#arabic-text').checked && !document.querySelector('#arabic-text').disabled",'Arabic preview disabled');
  assert.equal(JSON.parse(await fs.readFile(arabicPreference,'utf8')).enabled,false);
  passed.push('Arabic preview checkbox shows the experimental feature description and persists enabling and disabling');
  await wait("document.querySelector('aside [data-version]').textContent==="+JSON.stringify(version),'release version');
  assert.equal(await evaluate('document.title'),'FagriShot');
  assert.equal(await evaluate("document.querySelector('#setup h2').innerText"),'Fire Emblem: Fortune\u2019s Weave');
  assert.equal(await evaluate("document.querySelector('aside small').innerText"),'Windows x64 \u00b7 '+version+' preview');
  assert.equal(await evaluate("Array.from(document.querySelectorAll('#setup [data-action]'),b=>b.textContent).join('|')"),'Build game code|Play');
  assert.equal(await evaluate("Array.from(document.querySelectorAll('#setup [data-pick]'),b=>b.dataset.pick).join('|')"),'ExeFS|RomFS');
  await fs.writeFile(path.join(run,'setup.png'),Buffer.from((await cdp('Page.captureScreenshot')).data,'base64'));
  passed.push('setup and retry', 'UTF-8 title and version', 'two folder pickers, one build button and Play');
  const existingIni=path.join(path.dirname(settingsFile),'fefw.ini');
  await fs.writeFile(existingIni,'; keep this comment\n[fefw]\nrender = 800x600\n[other]\nvalue = untouched\n');
  const receipt=packaged ? path.join(local,'FagriShot/build/play-ready.json') : path.join(isolated,'work/private/play-ready.json');
  await fs.mkdir(path.dirname(receipt),{recursive:true});
  await fs.writeFile(receipt,'{"test":"unchanged"}');
  await click('#graphics-open');
  await wait("!document.querySelector('#graphics-output').disabled && document.querySelector('#graphics-scale').value==='fixed'",'graphics settings');
  assert.equal(await evaluate("document.querySelector('#graphics-upscaler option[value=dlss]').disabled"),true);
  assert.equal(await evaluate("document.querySelector('#graphics-ray_reflections').value"),'off');
  assert.equal(await evaluate("document.querySelector('#graphics-window').value"),'borderless');   // the engine's default
  for (const [key,value] of Object.entries({output:'2160p',scale:'1.0',fps:'60',reflections:'reduced',upscaler:'auto',ray_reflections:'on',window:'windowed'})) {
    await evaluate(`var option=document.querySelector('#graphics-${key}'); option.value=${JSON.stringify(value)}; option.dispatchEvent(new Event('change'))`);
  }
  await click('#graphics-save');
  await wait("document.querySelector('#graphics-message').textContent.includes('saved for the next game') && !document.querySelector('#graphics-close').disabled",'graphics saved');
  const savedIni=await fs.readFile(existingIni,'utf8');
  for (const setting of ['; keep this comment','value = untouched','output = 2160p','render_ratio = 1.0','fps60 = 1','upscaler = auto','reflections = reduced','[experimental]','rt_visible_reflections = true']) assert.ok(savedIni.includes(setting),setting);
  assert.equal(await fs.readFile(receipt,'utf8'),'{"test":"unchanged"}');
  await click('#graphics-close');
  await click('#graphics-open');
  await wait("!document.querySelector('#graphics-output').disabled && document.querySelector('#graphics-fps').value==='60'",'stored graphics on reopen');
  assert.equal(await evaluate("document.querySelector('#graphics-scale').value"),'1.0');
  assert.equal(await evaluate("document.querySelector('#graphics-ray_reflections').value"),'on');
  assert.equal(await evaluate("document.querySelector('#graphics-window').value"),'windowed');
  assert.match(await fs.readFile(path.join(path.dirname(settingsFile),'controls.ini'),'utf8'),/\[display\]\s+window_mode = windowed/);
  assert.equal(await evaluate("document.querySelector('#play').disabled"),true);
  await evaluate("document.querySelector('#graphics-panel').scrollIntoView({block:'center'})");
  await fs.writeFile(path.join(run,'graphics.png'),Buffer.from((await cdp('Page.captureScreenshot')).data,'base64'));
  await click('#graphics-close');
  passed.push('native graphics editor saves and reloads 4K native, 60 FPS, upscaler and screen-space reflections', 'experimental hardware-ray setting defaults off and persists separately from screen-space reflections', 'graphics changes preserve other INI values and private build readiness', 'missing Streamline files disable the DLSS choice');
  const exampleInputs=path.join(os.tmpdir(),path.basename(run),'日本語 – اختبار é');
  const invalid=path.join(exampleInputs,'missing-exefs');
  await input('exefs',' ');
  assert.equal(await evaluate("document.querySelector('#build-code').disabled && document.querySelector('#play').disabled"),true);
  await input('exefs',invalid);
  await input('romfs',path.join(exampleInputs,'missing-romfs'));
  await click('#build-code');
  await wait("!document.querySelector('#build-code').disabled && document.querySelector('#output').textContent.includes('ExeFS')",'actual missing-input diagnostic');
  assert.equal(await evaluate("document.querySelector('#play').disabled"),true);
  passed.push('missing input prevents Play', 'invalid folders return CLI diagnostic');
  await click('[data-page=data]');
  await click('[data-action=doctor]');
  await wait("document.querySelector('#output').textContent.includes('Updates: choose') && !document.querySelector('[data-action=backup]').disabled",'diagnostics');
  const saves=path.join(local,'FagriShot','saves');
  await fs.mkdir(saves,{recursive:true});
  await fs.writeFile(path.join(saves,'fixture'),'original synthetic save');
  await click('[data-action=backup]');
  await wait("document.querySelector('#feedback').textContent==='Finished.' && !document.querySelector('#restore').disabled",'backup');
  const target=await evaluate("document.querySelector('#snapshot').value");
  await fs.writeFile(path.join(saves,'fixture'),'changed synthetic save');
  const extra=await promisify(execFile)(isolatedExe,['backup'],{env:{...process.env,LOCALAPPDATA:local},windowsHide:true});
  assert.notEqual(target,extra.stdout.trim());
  await click('[data-action=backups]');
  await wait("Array.from(document.querySelector('#snapshot').options,o=>o.value).length===2 && !document.querySelector('#restore').disabled",'snapshot list refresh');
  assert.equal(await evaluate("document.querySelector('#snapshot').value"),target);
  // The question is a part of the window. Nothing happens before it is answered, and the keyboard is on Cancel.
  const saved=()=>fs.readFile(path.join(saves,'fixture'),'utf8');
  const question="document.querySelector('#question').open && [document.querySelector('#question-text').textContent,document.querySelector('#question-yes').textContent,document.querySelector('#question-no').textContent,document.activeElement.id].join('|')";
  await click('#restore');
  assert.match(await wait(question,'the question before Restore'),/^Restore the saves of .+\? FagriShot will back up your current saves first\.\|Restore\|Cancel\|question-no$/);
  await sleep(700);
  assert.equal(await saved(),'changed synthetic save');
  await click('#question-no');
  await sleep(700);
  assert.equal(await saved(),'changed synthetic save');
  assert.equal(await evaluate("document.querySelector('#restore').disabled"),false);
  await click('#language');
  await click('#restore');
  assert.match(await wait(question,'the question in Arabic'),/^هل تريد استعادة ملفات الحفظ .+\|استعادة\|إلغاء\|question-no$/);
  await cdp('Input.dispatchKeyEvent',{type:'keyDown',key:'Escape',code:'Escape',windowsVirtualKeyCode:27});
  await wait("!document.querySelector('#question').open",'Escape');
  await click('#language');
  await click('#restore');
  await click('#question-yes');
  await until(async()=>await saved()==='original synthetic save','restore');
  await wait("document.querySelector('#feedback').textContent==='Finished.' && !document.querySelector('#restore').disabled",'the end of the restore');
  assert.equal(await evaluate("document.querySelector('#exefs').value"),invalid);
  await click('[data-page=about]');
  assert.ok((await evaluate("document.querySelector('#about').innerText")).includes('thunderq10'));
  passed.push('diagnostics and credits','snapshots are listed without changing the chosen restore target',
    'Restore asks in the language of the window, and nothing happens before the answer','unsaved Unicode paths survive backup');

  // Mods: real archives, dropped on the window through the same event Windows sends.
  const samples=path.join(run,'samples'), modsFolder=path.join(local,'FagriShot/mods');
  const archive=async (name,files)=>{
    const folder=path.join(samples,name+'-files');
    for (const [file,data] of Object.entries(files)) {
      await fs.mkdir(path.dirname(path.join(folder,file)),{recursive:true});
      await fs.writeFile(path.join(folder,file),data);
    }
    const target=path.join(samples,name);
    await promisify(execFile)(path.join(process.env.SystemRoot,'System32/tar.exe'),['-a','-cf',target,'-C',folder,...await fs.readdir(folder)],{windowsHide:true});
    return target;
  };
  const drop=(...files)=>evaluate(`window.__TAURI_INTERNALS__.invoke('plugin:event|emit_to',{target:{kind:'Webview',label:'main'},
    event:'tauri://drag-drop',payload:{paths:${JSON.stringify(files)},position:{x:1,y:1}}})`);
  const rows=()=>evaluate("Array.from(document.querySelectorAll('#mods-list li'),li=>li.dataset.mod+(li.querySelector('.switch').checked?'+':'-')).join('|')");
  const settled="!document.querySelector('#mods-add').disabled";
  await click('nav [data-page=mods]');
  await wait(settled+" && !document.querySelector('#mods-empty').hidden",'empty mods page');
  await drop(await archive('first.zip',{'First – é/romfs/UI/a.bin':'one','First – é/mod.json':JSON.stringify({name:'First – é',version:'1.0',description:'https://example.org/'+'x'.repeat(300)})}));
  await wait("document.querySelectorAll('.offer').length===1 && !document.querySelector('#mods-confirm').disabled",'one mod offered');
  assert.equal(await exists(path.join(modsFolder,'First – é')),false);
  await click('#mods-confirm');
  await wait(settled+" && document.querySelectorAll('#mods-list li').length===1",'first mod added');
  assert.equal(await fs.readFile(path.join(modsFolder,'First – é/romfs/UI/a.bin'),'utf8'),'one');
  await drop(await archive('pack.zip',{'Second/romfs/UI/a.bin':'two','Third/exefs/main.ips':'code'}),path.join(samples,'first.zip'));
  await wait("document.querySelectorAll('.offer').length===2 && document.querySelector('#mods-message').textContent.endsWith('was read. Add the other files one after the other.')",'a pack');
  assert.equal(await evaluate("document.querySelectorAll('.offer input')[1].disabled"),true);
  await click('#mods-confirm');
  await wait(settled+" && document.querySelectorAll('#mods-list li').length===2",'second mod added');
  assert.equal(await rows(),'First – é+|Second+');
  assert.ok((await evaluate("document.querySelector('#mods-list li details').textContent")).includes('Second'));
  await click('#mods-list li:last-child .mod-order button');
  await wait(settled+" && document.querySelector('#mods-list li').dataset.mod==='Second'",'new order');
  await evaluate("document.querySelector('#mods-list li .switch').focus()");
  await click('#mods-list li .switch');
  await wait(settled+" && !document.querySelector('#mods-list li .switch').checked",'mod switched off');
  assert.equal(await evaluate("document.activeElement===document.querySelector('#mods-list li .switch')"),true);
  // A contrast theme of Windows takes the colours away. On and off still differ.
  await cdp('Emulation.setEmulatedMedia',{features:[{name:'forced-colors',value:'active'}]});
  const look=await evaluate("Array.from(document.querySelectorAll('#mods-list .switch'),s=>[getComputedStyle(s).backgroundColor,getComputedStyle(s,'::after').backgroundColor])");
  await cdp('Emulation.setEmulatedMedia',{features:[]});
  assert.notDeepEqual(look[0],look[1]);
  assert.ok(look.every(([track,knob])=>track!==knob));
  await click('#mods-enabled');
  await wait(settled+" && document.querySelector('#mods-list').classList.contains('unused')",'all mods switched off');
  const stored=JSON.parse(await fs.readFile(path.join(path.dirname(settingsFile),'mods.json'),'utf8'));
  assert.deepEqual([stored.enabled,stored.order,stored.on.Second],[false,['Second','First – é'],false]);
  await click('#mods-refresh');
  await wait(settled,'refreshed list');
  assert.equal(await rows(),'Second-|First – é+');
  await click('#mods-list li .remove');
  assert.match(await wait(question,'the question before Remove'),/^Remove \u2068Second\u2069\? Its folder goes to the Recycle Bin\.\|Remove\|Cancel\|question-no$/);
  await click('#question-no');
  await sleep(700);
  assert.equal(await exists(path.join(modsFolder,'Second')),true);
  // The picker of a folder: a second click opens no second one, and its title has the language of the window.
  await click('#language');
  await evaluate("document.querySelector('#mods-add-folder').click();document.querySelector('#mods-add-folder').click()");
  await powershell('-File',path.join(root,'tests/launcher/select_folder.ps1'),'-LauncherPid',String(pid),'-Title','اختر مجلد التعديل','-Folder',path.join(samples,'first.zip-files'));
  await wait(settled+" && document.querySelectorAll('.offer').length===1",'a mod in a folder');
  await click('#mods-offer button:not(.primary)');
  await wait(settled+" && document.querySelector('#mods-offer').hidden",'an offer turned down');
  await click('#language');
  // The smallest window, and a long word in a description.
  await cdp('Emulation.setDeviceMetricsOverride',{width:860,height:560,deviceScaleFactor:1,mobile:false});
  await evaluate("document.querySelectorAll('#mods-list details').forEach(d=>d.open=true)");
  const fits="document.documentElement.scrollWidth<=document.documentElement.clientWidth && Array.from(document.querySelectorAll('#mods-list details p'),p=>p.scrollWidth<=p.clientWidth).every(Boolean)";
  assert.equal(await evaluate(fits),true);
  await drop(path.join(samples,'pack.zip-files/Second/romfs/UI/a.bin'));
  await wait(settled+" && document.querySelector('#mods-message').textContent.startsWith('Choose a .zip')",'unsupported file');
  await fs.writeFile(path.join(run,'mods.png'),Buffer.from((await cdp('Page.captureScreenshot')).data,'base64'));
  passed.push('dropped archives are offered before anything is added','mods can be sorted, switched and kept, one by one and all together',
    'code-only mods cannot be chosen','declined removal keeps the mod','an unsupported file is explained','several dropped files are taken one by one',
    'a switch keeps the keyboard and shows its state in a contrast theme','one picker at a time, which belongs to the window and speaks its language');

  // The Arabic window: every page reads from right to left, and nothing is wider than the window.
  await click('#language');
  assert.deepEqual(await evaluate("[document.documentElement.lang,document.documentElement.dir]"),['ar','rtl']);
  for (const page of ['setup','mods','data','about']) {
    await click('nav [data-page='+page+']');
    assert.equal(await evaluate("Array.from(document.querySelectorAll('[data-t]')).filter(e=>!e.textContent.trim()).length"),0);
    assert.equal(await evaluate(fits),true);
    assert.match(await evaluate("document.querySelector('#title').textContent"),/[\u0600-\u06FF]/);
    await fs.writeFile(path.join(run,'arabic-'+page+'.png'),Buffer.from((await cdp('Page.captureScreenshot')).data,'base64'));
  }
  assert.match(await evaluate("document.querySelector('#mods-message').textContent"),/[\u0600-\u06FF]/);
  await click('#language');
  assert.equal(await evaluate("document.documentElement.dir+document.querySelector('#title').textContent"),'ltrAbout FagriShot');
  passed.push('the window switches between English and Arabic, right to left, without cut-off pages');
});

// The fixture replaces the expensive private game build with the same phase and status protocol.
const fixture=path.join(run,'fixture'), fakeExe=path.join(fixture,'FagriShotLauncher.exe');
for (const sub of ['fagrishot','scripts','compatibility']) await fs.mkdir(path.join(fixture,sub),{recursive:true});
await fs.writeFile(path.join(fixture,'fagrishot/__main__.py'),'');
await fs.writeFile(path.join(fixture,'compatibility/supported.json'),'{}');
await fs.copyFile(path.join(root,'tests/launcher/player_fixture.py'),path.join(fixture,'scripts/fagrishot.py'));
await fs.copyFile(exe,fakeExe);
const interpreter=path.join(path.dirname(exe),'tools/python');
const marker = path.join(fixture,'player-package.json');
await fs.writeFile(marker,JSON.stringify({schema:1,kind:'fagrishot-player'}));
await assert.rejects(promisify(execFile)(fakeExe,['status','--json'],{env:{...process.env,LOCALAPPDATA:local},windowsHide:true}),
  error => error.code===2 && error.stderr.includes('missing tools/python/python.exe') && error.stderr.includes('Extract All'));
await session(fakeExe,[],path.join(run,'missing-python-webview'),local,async({evaluate,wait,click})=>{
  await wait("!document.querySelector('#settings-warning').hidden && document.querySelector('#settings-warning').textContent.includes('missing tools/python/python.exe')",'missing bundled Python on Game setup');
  assert.equal(await evaluate("document.querySelector('#build-code').disabled"),true);
  await wait("document.querySelector('#arabic-coverage').textContent.includes('missing tools/python') && document.querySelector('#mods-message').textContent.includes('missing tools/python')",'every part without Python');
  if (await exists(path.join(interpreter,'python.exe'))) {
    await fs.mkdir(path.join(fixture,'tools'),{recursive:true});
    await fs.symlink(interpreter,path.join(fixture,'tools/python'),'junction');
  } else {
    await fs.unlink(marker);
    await fs.mkdir(path.join(fixture,'recomp/games/fefw'),{recursive:true});
    await fs.writeFile(path.join(fixture,'recomp/games/fefw/config.py'),'');
  }
  await click('#retry');
  await wait("!document.querySelector('[data-pick=ExeFS]').disabled && !document.querySelector('#mods-add').disabled && document.querySelectorAll('#mods-list li').length===1 && document.querySelector('#arabic-coverage').textContent==='Arabic preview files are unavailable.'",'every part after Retry');
});
passed.push('incomplete player bundle reports extraction error without a system-Python fallback','Retry repairs every part of the window');
const fakeData=path.join(run,'fixture-data'), state=path.join(fakeData,'FagriShot');
const exefs=path.join(run,'exefs あ'),romfs=path.join(run,'romfs é');
for (const folder of [state,exefs,romfs]) await fs.mkdir(folder,{recursive:true});
await session(fakeExe,[],path.join(run,'fixture-webview'),fakeData,async({evaluate,wait,click,input,cdp,pid})=>{
  await wait("!document.querySelector('[data-pick=ExeFS]').disabled",'fixture overview');
  assert.equal(await evaluate("document.querySelector('#play').disabled"),true);
  const browse=async (kind,folder)=>{
    await click('[data-pick='+kind+']');
    await powershell('-File',path.join(root,'tests/launcher/select_folder.ps1'),'-LauncherPid',String(pid),'-Title','Select extracted '+kind,'-Folder',folder);
    await wait('document.getElementById('+JSON.stringify(kind.toLowerCase())+').value==='+JSON.stringify(folder),'native folder picker result');
  };
  await browse('ExeFS',exefs);
  assert.equal(await evaluate("document.querySelector('#build-code').disabled"),true);
  await browse('RomFS',romfs);
  await fs.writeFile(path.join(state,'pause'),'');
  await click('#build-code');
  await wait("document.querySelector('#build-phase').textContent.includes('Step 2 of 3') && !document.querySelector('#cancel').hidden",'visible build phase and Cancel');
  assert.equal(await evaluate("document.querySelector('#exefs').disabled && document.querySelector('#play').disabled"),true);
  await fs.writeFile(path.join(run,'build-progress.png'),Buffer.from((await cdp('Page.captureScreenshot')).data,'base64'));
  await click('#cancel');
  await wait("document.querySelector('#feedback').textContent.startsWith('Cancelled.') && !document.querySelector('#build-code').disabled",'cancelled build');
  assert.equal(await evaluate("document.querySelector('#play').disabled"),true);
  assert.equal(await exists(path.join(state,'fixture-receipt.json')),false);
  await fs.unlink(path.join(state,'pause'));
  await click('#build-code');
  await wait("!document.querySelector('#play').disabled && document.querySelector('#feedback').textContent.includes('ready to play')",'completed build');
  assert.deepEqual(JSON.parse(await fs.readFile(path.join(state,'fixture-receipt.json'),'utf8')),{exefs,romfs});
  await input('romfs',romfs+' changed');
  assert.equal(await evaluate("document.querySelector('#play').disabled"),true);
  assert.equal(await evaluate("document.querySelector('#snapshot').value"),'');
  // As Explorer copies a path. The quotation marks are not sent.
  await input('romfs','"'+romfs+'"');
  await click('#play');
  await wait("document.querySelector('#feedback').textContent==='Finished.' && !document.querySelector('#play').disabled",'Play returned');
  assert.equal(await evaluate("document.querySelector('#output').textContent"),'Checking the selected ExeFS and RomFS.\n\ufffd from a driver\nStarting FagriShot.\n');
  assert.equal(await evaluate("document.querySelector('#snapshot').value"),'20261101T102006838211Z-78a53bb3');
  assert.equal((await fs.readFile(path.join(state,'plays.txt'),'utf8')).trim(),'fixture Play');
  passed.push('both native folder pickers return the selected Unicode directories',
    'selected Unicode locations reach one backend command', 'build phases stream visibly',
    'Cancel stops the running build and leaves Play disabled','retry builds and enables ready saved inputs',
    'changing a selected path disables Play', 'GUI Play uses the ready paths, also with quotation marks', 'the backup that Play makes is offered at once',
    'the log goes on after a line that is not UTF-8');

  await click('nav [data-page=mods]');
  await click('#mods-list li .remove');
  assert.equal(await exists(path.join(state,'removed')),false);
  await click('#question-yes');
  await wait("!document.querySelector('#mods-empty').hidden",'a removed mod');
  assert.equal(await exists(path.join(state,'removed')),true);
  await click('#tab-find');
  await wait("document.querySelectorAll('#find-list li').length===1 && !document.querySelector('#find-more').hidden",'shared mods');
  // What is typed without searching does not change the search that "Show more" continues.
  await evaluate("document.querySelector('#find-text').value='typed only'");
  await click('#find-more');
  await wait("document.querySelectorAll('#find-list li').length===2 && document.querySelector('#find-more').hidden",'second page');
  await click('#find-list li button');
  await wait("document.querySelectorAll('.find-file').length===4",'files of a shared mod');
  assert.deepEqual(await evaluate("Array.from(document.querySelectorAll('.find-file'),f=>{const b=f.querySelector('button');return b?!b.disabled:null})"),[true,true,null,false]);
  await click('.find-file:nth-of-type(2) button');
  await wait("document.querySelector('#find-bar')?.value===50",'download progress');
  assert.equal(await evaluate("document.querySelector('#mods-add').disabled"),true);
  assert.deepEqual(await evaluate("Array.from(document.querySelectorAll('.find-file > button'),b=>b.disabled)"),[true,true]);
  // The card can be closed. The progress and its Cancel button stay.
  await click('#find-list li button');
  await wait("!document.querySelector('#find-running').hidden && document.querySelector('#find-running #find-bar').value===50",'the download outside its card');
  await click('#find-running button');
  await wait("document.querySelector('#find-status').textContent==='The download was cancelled.' && !document.querySelector('#find-bar')",'cancelled download');
  await click('#find-list li button');
  await wait("document.querySelectorAll('.find-file').length===4 && !document.querySelector('.find-file > button').disabled",'the same mod, asked again');
  await evaluate("document.querySelector('#find-text').value=''");
  await evaluate("var sort=document.querySelector('#find-sort');sort.value='newest';sort.dispatchEvent(new Event('change'))");
  await wait("document.querySelector('#find-status').textContent==='' && document.querySelectorAll('#find-list li').length===1",'a new list without the old message');
  await click('#find-list li button');
  await wait("document.querySelectorAll('.find-file').length===4",'files again');
  await click('.find-file button');
  await wait("!document.querySelector('#mods-installed').hidden && !document.querySelector('#mods-offer').hidden && !document.querySelector('#mods-confirm').disabled",'downloaded mod offered');
  await click('#tab-find');
  await evaluate("document.querySelector('#find-text').value='nothing';document.querySelector('#find-form').requestSubmit()");
  await wait("document.querySelector('#find-status').textContent==='No mods found.'",'empty search');
  passed.push('shared mods are listed page by page and searched','only files that can work and are confirmed clean can be downloaded',
    'a download shows its progress, can be cancelled even when its card is closed, and is offered before anything is added');
});

// Play checks the files before the game opens. Without its window it goes on, and the window comes back only if the game does not open.
const plays=async()=>(await fs.readFile(path.join(state,'plays.txt'),'utf8')).trim().split(/\r?\n/).length;
const waitFor=async(f,label)=>{ for (const end=Date.now()+20000; Date.now()<end; await sleep(50)) if (await f()) return; throw Error('Timed out waiting for '+label); };
for (const broken of [false,true]) {
  await fs.writeFile(path.join(state,'slow'),'');
  if (broken) await fs.writeFile(path.join(state,'broken'),'');
  await session(fakeExe,[],path.join(run,'closed-webview'),fakeData,async({evaluate,wait,click,app})=>{
    await wait("!document.querySelector('#play').disabled",'Play');
    if (await evaluate("document.documentElement.lang")==='en') await click('#language');
    const before=await plays();
    await click('#play');
    await wait("document.querySelector('#output').textContent.includes('from a driver')",'the checks before the game');
    assert.equal(await launcherWindow(app.pid),'shown');
    assert.equal(await launcherWindow(app.pid,true),'hidden');
    assert.equal(app.exitCode,null);
    await fs.unlink(path.join(state,'slow'));
    if (broken) {
      await waitFor(async()=>await launcherWindow(app.pid)==='shown','the window with the reason');
      assert.equal(await evaluate("document.querySelector('#output').textContent.trim().split('\\n').at(-1)"),'لا توجد لعبة مبنية مكتملة. اضغط «بناء اللعبة».');
      assert.match(await evaluate("document.querySelector('#feedback').textContent"),/^توقفت العملية/);
      await fs.unlink(path.join(state,'broken'));
    } else {
      await waitFor(()=>app.exitCode!==null,'the end of the closed launcher');
      assert.equal(app.exitCode,0);
      await waitFor(async()=>await plays()===before+1,'the game');
    }
  });
}
passed.push('closing the window while Play starts does not keep the game from opening','a Play that fails without its window brings it back and says why in Arabic');

// An update from the first look to the new version. The fixture stands in for the download; the exchange of the files is the real one.
const area=path.join(fixture,'.update'), updateProfile=path.join(run,'update-webview');
await session(fakeExe,[],updateProfile,fakeData,async({evaluate,wait,click})=>{
  const text=selector=>evaluate("document.querySelector("+JSON.stringify(selector)+").textContent");
  await wait("!document.querySelector('[data-pick=ExeFS]').disabled",'overview');
  await click('nav [data-page=about]');
  await click('#update-check');
  await wait("document.querySelector('#update-result').textContent==='You have the latest version, 1.0.0.'",'no newer version');
  assert.equal(await evaluate("document.querySelector('#update-install').hidden && document.querySelector('#update-note').hidden"),true);
  assert.equal(await evaluate("document.querySelector('#update-auto').checked"),true);
  await click('#update-auto');
  await fs.writeFile(path.join(state,'newer'),'');
});
await session(fakeExe,[],updateProfile,fakeData,async({evaluate,wait,click,app})=>{
  await wait("!document.querySelector('[data-pick=ExeFS]').disabled",'overview');
  await sleep(1500);
  assert.equal(await evaluate("document.querySelector('#update-note').hidden && !document.querySelector('#update-auto').checked"),true);
  await evaluate("document.querySelector('#update-auto').click()");
  // Closing the window stops an update that is being made ready. It goes on another time.
  await click('#update-check');
  await wait("!document.querySelector('#update-install').hidden && !document.querySelector('#update-install').disabled",'the Update button');
  await click('#update-install');
  await wait("document.querySelector('#update-bar').value===50",'the download of the update');
  assert.equal(await launcherWindow(app.pid,true),'gone');
  await waitFor(()=>app.exitCode!==null,'the closed launcher');
  assert.equal((await powershell('-Command',"@(Get-CimInstance Win32_Process -Filter \"Name='python.exe'\" | Where-Object CommandLine -like '*"+path.basename(run)+"*update-prepare*').Count")).stdout.trim(),'0');
});
passed.push('the window looks for a newer version by itself only while the player wants that','closing the window stops the download of an update');
{
  const portProbe=net.createServer();
  await new Promise(resolve=>portProbe.listen(0,'127.0.0.1',resolve));
  const port=portProbe.address().port;
  await new Promise(resolve=>portProbe.close(resolve));
  const app=spawn(fakeExe,[],{windowsHide:true,env:{...process.env,LOCALAPPDATA:fakeData,WEBVIEW2_USER_DATA_FOLDER:updateProfile,
    WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS:'--remote-debugging-port='+port}});
  const until=async(f,label)=>{ let last; for (const end=Date.now()+65000; Date.now()<end; await sleep(100)) try { const v=await f(); if (v) return v; } catch (e) { last=e; } throw Error('Timed out waiting for '+label+' '+(last||'')); };
  const page=async()=>{
    const target=await until(async()=>(await (await fetch('http://127.0.0.1:'+port+'/json/list')).json()).find(p=>p.type==='page'&&p.url.includes('tauri.localhost')),'the page');
    const ws=new WebSocket(target.webSocketDebuggerUrl);
    await new Promise((resolve,reject)=>{ws.onopen=resolve;ws.onerror=reject;});
    let next=0; const calls=new Map();
    ws.onmessage=e=>{const m=JSON.parse(e.data); calls.get(m.id)?.(m.result); calls.delete(m.id);};
    return {close:()=>ws.close(),evaluate:expression=>new Promise((resolve,reject)=>{const id=++next; calls.set(id,r=>r?.exceptionDetails?reject(Error(r.exceptionDetails.text)):resolve(r?.result?.value)); ws.send(JSON.stringify({id,method:'Runtime.evaluate',params:{expression,returnByValue:true}}));})};
  };
  let view=await page();
  const wait=(expression,label)=>until(()=>view.evaluate(expression),label), click=selector=>view.evaluate('document.querySelector('+JSON.stringify(selector)+').click()');
  await wait("document.querySelector('#update-note')?.textContent==='Update to 9.9.9' && !document.querySelector('#update-note').hidden",'the hint in the side bar');
  await click('#update-note');
  await wait("!document.querySelector('#about').hidden && document.querySelector('#update-install').textContent==='Update to 9.9.9'",'the Update button');
  await click('#update-install');
  await wait("document.querySelector('#update-amount').textContent==='2 of 4 MB' && document.querySelector('#update-bar').value===50",'progress of the download');
  assert.equal(await view.evaluate("document.querySelector('#update-install').hidden && document.querySelector('#mods-add').disabled && document.querySelector('#build-code').disabled && document.querySelector('#update-check').disabled"),true);
  await click('#update-cancel');
  await wait("document.querySelector('#update-progress').hidden && document.querySelector('#update-result').textContent==='The download was cancelled.'",'a cancelled update');
  await click('#update-install');
  await wait("document.querySelector('#update-result').textContent==='The download is damaged. Try again.' && !document.querySelector('#update-install').disabled",'a failed update');
  assert.equal(await view.evaluate("document.querySelector('#mods-add').disabled"),false);
  assert.equal(await view.evaluate("document.querySelector('#update-open').textContent"),'Open download page');
  passed.push('a newer version shows Update in the side bar and under About','an update shows its progress and blocks other actions, can be cancelled, and explains a failure');
  // What the real backend would have made ready.
  for (const name of ['scripts','compatibility']) await fs.cp(path.join(fixture,name),path.join(area,'new',name),{recursive:true});
  await fs.writeFile(path.join(area,'new/compatibility/new.txt'),'9.9.9');
  await fs.writeFile(path.join(fixture,'mine.txt'),'player');
  const newer=Buffer.concat([await fs.readFile(exe),Buffer.from('9.9.9')]), mark=data=>data.length+'-'+crc32(data).toString(16).padStart(8,'0');
  for (const place of ['new/FagriShotLauncher.exe','FagriShotUpdate.exe']) await fs.writeFile(path.join(area,place),newer);
  await fs.writeFile(path.join(area,'plan.json'),JSON.stringify({schema:1,from:'1.0.0',to:'9.9.9',old:['compatibility','scripts'],new:['compatibility','scripts'],
    launcher:[mark(await fs.readFile(fakeExe)),mark(newer)]}));
  await click('#update-install');
  await until(()=>app.exitCode!==null,'the old window to close');
  view.close();
  view=await page();
  await wait("document.querySelector('#update-notice-text')?.textContent==='FagriShot was updated to version 9.9.9.' && !document.querySelector('#update-notice').hidden",'the message of the new version');
  assert.equal(await fs.readFile(path.join(fixture,'compatibility/new.txt'),'utf8'),'9.9.9');
  assert.equal(await fs.readFile(path.join(fixture,'mine.txt'),'utf8'),'player');
  assert.deepEqual((await fs.readdir(path.join(area,'old'))).sort(),['compatibility','scripts']);
  assert.deepEqual(await fs.readdir(path.join(area,'new')),[]);
  assert.equal(mark(await fs.readFile(fakeExe)),mark(newer));
  await click('#update-notice-close');
  await wait("document.querySelector('#update-notice').hidden",'closed message');
  await sleep(1500);         // The window asks a second time, for the tidying up.
  assert.equal(await view.evaluate("document.querySelector('#update-notice').hidden"),true);
  view.close();
  await promisify(execFile)('powershell.exe',['-NoProfile','-Command','Get-Process FagriShotLauncher | Where-Object Path -eq '+"'"+fakeExe.replaceAll("'","''")+"'"+' | Stop-Process -Force'],{windowsHide:true});
  passed.push('Update closes the window, exchanges the files and opens the new version, which says so');
}
if (direct) {
  const profile=path.join(run,'direct-success-webview');
  await promisify(execFile)(fakeExe,['--play-game'],{windowsHide:true,timeout:30000,
    env:{...process.env,LOCALAPPDATA:fakeData,WEBVIEW2_USER_DATA_FOLDER:profile}});
  assert.equal(await plays(),3);
  assert.equal(await exists(profile),false);
  passed.push('successful direct Play bypasses setup');
}
await fs.writeFile(path.join(run,'verification.json'),JSON.stringify({exe,version,passed},null,2));
console.log('Verified Windows player launcher:',run);
