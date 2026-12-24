// Exercise the installed Windows launcher in isolated WebView2 profiles.
import {execFile, spawn} from 'node:child_process';
import {promisify} from 'node:util';
import fs from 'node:fs/promises';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import {fileURLToPath} from 'node:url';
import assert from 'node:assert/strict';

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
    await check({evaluate,wait,click,input,cdp,pid:app.pid});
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
await session(isolatedExe,direct?['--play-game']:[],path.join(run,'webview'),local,async({evaluate,wait,click,input,cdp})=>{
  await wait("document.querySelector('#retry')?.hidden === false",'unreadable settings recovery');
  assert.equal(await evaluate("document.querySelector('#build-code').disabled && document.querySelector('#play').disabled"),true);
  if (direct) {
    await wait("!document.querySelector('#direct-play-error').hidden && document.querySelector('#play-diagnostic').textContent.includes('Unsupported settings version')",'direct Play diagnostic');
    passed.push('failed direct Play opens setup with CLI diagnostic');
  }
  await fs.writeFile(settingsFile,'{');
  await click('#retry');
  await wait("!document.querySelector('#settings-warning').hidden && !document.querySelector('[data-pick=ExeFS]').disabled",'repairable settings');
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
  await wait("document.querySelector('#output').textContent.includes('Updates: manual') && !document.querySelector('[data-action=backup]').disabled",'diagnostics');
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
  await evaluate("window.confirm=()=>false;document.querySelector('#restore').click()");
  assert.equal(await fs.readFile(path.join(saves,'fixture'),'utf8'),'changed synthetic save');
  await evaluate("window.confirm=()=>true;document.querySelector('#restore').click()");
  await wait("document.querySelector('#feedback').textContent==='Finished.' && !document.querySelector('#restore').disabled",'restore');
  assert.equal(await fs.readFile(path.join(saves,'fixture'),'utf8'),'original synthetic save');
  assert.equal(await evaluate("document.querySelector('#exefs').value"),invalid);
  await click('[data-page=about]');
  assert.ok((await evaluate("document.querySelector('#about').innerText")).includes('thunderq10'));
  passed.push('diagnostics and credits','snapshots are listed without changing the chosen restore target',
    'declined and confirmed restore','unsaved Unicode paths survive backup');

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
  const drop=file=>evaluate(`window.__TAURI_INTERNALS__.invoke('plugin:event|emit_to',{target:{kind:'Webview',label:'main'},
    event:'tauri://drag-drop',payload:{paths:[${JSON.stringify(file)}],position:{x:1,y:1}}})`);
  const rows=()=>evaluate("Array.from(document.querySelectorAll('#mods-list li'),li=>li.dataset.mod+(li.querySelector('.switch').checked?'+':'-')).join('|')");
  const settled="!document.querySelector('#mods-add').disabled";
  await click('nav [data-page=mods]');
  await wait(settled+" && !document.querySelector('#mods-empty').hidden",'empty mods page');
  await drop(await archive('first.zip',{'First – é/romfs/UI/a.bin':'one','First – é/mod.json':JSON.stringify({name:'First – é',version:'1.0'})}));
  await wait("document.querySelectorAll('.offer').length===1 && !document.querySelector('#mods-confirm').disabled",'one mod offered');
  assert.equal(await exists(path.join(modsFolder,'First – é')),false);
  await click('#mods-confirm');
  await wait(settled+" && document.querySelectorAll('#mods-list li').length===1",'first mod added');
  assert.equal(await fs.readFile(path.join(modsFolder,'First – é/romfs/UI/a.bin'),'utf8'),'one');
  await drop(await archive('pack.zip',{'Second/romfs/UI/a.bin':'two','Third/exefs/main.ips':'code'}));
  await wait("document.querySelectorAll('.offer').length===2",'a pack');
  assert.equal(await evaluate("document.querySelectorAll('.offer input')[1].disabled"),true);
  await click('#mods-confirm');
  await wait(settled+" && document.querySelectorAll('#mods-list li').length===2",'second mod added');
  assert.equal(await rows(),'First – é+|Second+');
  assert.ok((await evaluate("document.querySelector('#mods-list li details').textContent")).includes('Second'));
  await click('#mods-list li:last-child .mod-order button');
  await wait(settled+" && document.querySelector('#mods-list li').dataset.mod==='Second'",'new order');
  await click('#mods-list li .switch');
  await wait(settled+" && !document.querySelector('#mods-list li .switch').checked",'mod switched off');
  await click('#mods-enabled');
  await wait(settled+" && document.querySelector('#mods-list').classList.contains('unused')",'all mods switched off');
  const stored=JSON.parse(await fs.readFile(path.join(path.dirname(settingsFile),'mods.json'),'utf8'));
  assert.deepEqual([stored.enabled,stored.order,stored.on.Second],[false,['Second','First – é'],false]);
  await click('#mods-refresh');
  await wait(settled,'refreshed list');
  assert.equal(await rows(),'Second-|First – é+');
  await evaluate("window.confirm=()=>false;document.querySelector('#mods-list li .remove').click()");
  assert.equal(await exists(path.join(modsFolder,'Second')),true);
  await drop(path.join(samples,'pack.zip-files/Second/romfs/UI/a.bin'));
  await wait(settled+" && document.querySelector('#mods-message').textContent.startsWith('Choose a .zip')",'unsupported file');
  await fs.writeFile(path.join(run,'mods.png'),Buffer.from((await cdp('Page.captureScreenshot')).data,'base64'));
  passed.push('dropped archives are offered before anything is added','mods can be sorted, switched and kept, one by one and all together',
    'code-only mods cannot be chosen','declined removal keeps the mod','an unsupported file is explained');

  // The Arabic window: every page reads from right to left, and nothing is wider than the window.
  await click('#language');
  assert.deepEqual(await evaluate("[document.documentElement.lang,document.documentElement.dir]"),['ar','rtl']);
  for (const page of ['setup','mods','data','about']) {
    await click('nav [data-page='+page+']');
    assert.equal(await evaluate("Array.from(document.querySelectorAll('[data-t]')).filter(e=>!e.textContent.trim()).length"),0);
    assert.equal(await evaluate('document.documentElement.scrollWidth<=document.documentElement.clientWidth'),true);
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
await session(fakeExe,[],path.join(run,'missing-python-webview'),local,async({evaluate,wait})=>{
  await wait("!document.querySelector('#settings-warning').hidden && document.querySelector('#settings-warning').textContent.includes('missing tools/python/python.exe')",'missing bundled Python on Game setup');
  assert.equal(await evaluate("document.querySelector('#build-code').disabled"),true);
});
passed.push('incomplete player bundle reports extraction error without a system-Python fallback');
if (await exists(path.join(interpreter,'python.exe'))) {
  await fs.mkdir(path.join(fixture,'tools'),{recursive:true});
  await fs.symlink(interpreter,path.join(fixture,'tools/python'),'junction');
} else {
  await fs.unlink(marker);
  await fs.mkdir(path.join(fixture,'recomp/games/fefw'),{recursive:true});
  await fs.writeFile(path.join(fixture,'recomp/games/fefw/config.py'),'');
}
const fakeData=path.join(run,'fixture-data'), state=path.join(fakeData,'FagriShot');
const exefs=path.join(run,'exefs あ'),romfs=path.join(run,'romfs é');
for (const folder of [state,exefs,romfs]) await fs.mkdir(folder,{recursive:true});
await session(fakeExe,[],path.join(run,'fixture-webview'),fakeData,async({evaluate,wait,click,input,cdp,pid})=>{
  await wait("!document.querySelector('[data-pick=ExeFS]').disabled",'fixture overview');
  assert.equal(await evaluate("document.querySelector('#play').disabled"),true);
  const browse=async (kind,folder)=>{
    await click('[data-pick='+kind+']');
    await promisify(execFile)('powershell.exe',['-NoProfile','-File',path.join(root,'tests/launcher/select_folder.ps1'),
      '-LauncherPid',String(pid),'-Kind',kind,'-Folder',folder],{windowsHide:true,timeout:35000});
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
  await input('romfs',romfs);
  await click('#play');
  await wait("document.querySelector('#feedback').textContent==='Finished.' && !document.querySelector('#play').disabled",'Play returned');
  assert.equal((await fs.readFile(path.join(state,'plays.txt'),'utf8')).trim(),'fixture Play');
  passed.push('both native folder pickers return the selected Unicode directories',
    'selected Unicode locations reach one backend command', 'build phases stream visibly',
    'Cancel stops the running build and leaves Play disabled','retry builds and enables ready saved inputs',
    'changing a selected path disables Play', 'GUI Play uses the ready paths');

  await click('nav [data-page=mods]');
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
  await click('.find-progress button');
  await wait("document.querySelector('#find-status').textContent==='The download was cancelled.' && !document.querySelector('#find-bar')",'cancelled download');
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
    'a download shows its progress, can be cancelled, and is offered before anything is added');
});
if (direct) {
  const profile=path.join(run,'direct-success-webview');
  await promisify(execFile)(fakeExe,['--play-game'],{windowsHide:true,timeout:30000,
    env:{...process.env,LOCALAPPDATA:fakeData,WEBVIEW2_USER_DATA_FOLDER:profile}});
  assert.equal((await fs.readFile(path.join(state,'plays.txt'),'utf8')).trim().split(/\r?\n/).length,2);
  assert.equal(await exists(profile),false);
  passed.push('successful direct Play bypasses setup');
}
await fs.writeFile(path.join(run,'verification.json'),JSON.stringify({exe,version,passed},null,2));
console.log('Verified Windows player launcher:',run);
