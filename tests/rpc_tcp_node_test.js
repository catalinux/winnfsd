const portOffset = Number(process.env.WINNFSD_TEST_PORT_OFFSET || 0);
const portmapPort = 111 + portOffset, mountPort = 1058 + portOffset, nfsPort = 2049 + portOffset;
const net = require('net');
const dgram = require('dgram');
const { spawn, execFileSync } = require('child_process');
const assert = require('assert');
const path = require('path');
const fs = require('fs');
const call = Buffer.alloc(40); [0x12345678,0,2,100000,2,0,0,0,0,0].forEach((n,i)=>call.writeUInt32BE(n,i*4));
const marker = (n,last=true) => {const b=Buffer.alloc(4); b.writeUInt32BE((last ? (n + 0x80000000) : n) >>> 0); return b};
const record = Buffer.concat([marker(40),call]);
const delay = ms => new Promise(r=>setTimeout(r,ms));
async function tcp(parts, reject=false, expectedXids=[0x12345678]) {
  const s = net.createConnection(portmapPort,'127.0.0.1');
  let buf=Buffer.alloc(0);
  const replySize = 28;
  const result = new Promise((resolve,rejectPromise)=>{
    s.setTimeout(3000,()=>rejectPromise(new Error('TCP timeout')));
    s.on('data',data=>{buf=Buffer.concat([buf,data]); if (buf.length>=expectedXids.length * replySize) resolve(buf)});
    s.on('end',()=>reject ? resolve(buf) : rejectPromise(new Error('closed early')));
    s.on('error',e=>reject ? resolve(buf) : rejectPromise(e));
  });
  await new Promise((resolve,rejectPromise)=>{s.once('connect',resolve); s.once('error',rejectPromise)});
  for (const part of parts) {s.write(part); await delay(20)}
  const out=await result; s.destroy();
  if (!reject) {
    assert.equal(out.length, expectedXids.length * replySize);
    expectedXids.forEach((xid, index) => {
      const offset = index * replySize;
      assert.equal(out.readUInt32BE(offset), 0x80000018);
      assert.equal(out.readUInt32BE(offset + 4), xid);
      assert.equal(out.readUInt32BE(offset + 24), 0);
    });
  }
}
async function udp() {
 const s=dgram.createSocket('udp4');
 const result=new Promise((resolve,reject)=>{const t=setTimeout(()=>reject(new Error('UDP timeout')),3000);s.on('message',m=>{clearTimeout(t);resolve(m)});s.on('error',reject)});
 s.send(call,portmapPort,'127.0.0.1'); const msg=await result;s.close();assert.equal(msg.readUInt32BE(0),0x12345678);assert.equal(msg.readUInt32BE(20),0);
}
const words = (...values) => {const b=Buffer.alloc(values.length*4);values.forEach((v,i)=>b.writeUInt32BE(v>>>0,i*4));return b};
const opaque = data => Buffer.concat([words(data.length),data,Buffer.alloc((4-data.length%4)%4)]);
async function rpc(port,prog,vers,proc,args,expectedAccept=0) {
 const body=Buffer.concat([words(0x12345678,0,2,prog,vers,proc,0,0,0,0),args]);
 const s=net.createConnection(port,'127.0.0.1');
 const reply=new Promise((resolve,reject)=>{
  let buf=Buffer.alloc(0);s.setTimeout(3000,()=>reject(new Error('RPC timeout')));s.on('error',reject);s.on('end',()=>reject(new Error('RPC closed early')));
  s.on('data',data=>{buf=Buffer.concat([buf,data]);if(buf.length>=4 && buf.length>=4+(buf.readUInt32BE(0)&0x7fffffff))resolve(buf.subarray(4))});
 });
 await new Promise((resolve,reject)=>{s.once('connect',resolve);s.once('error',reject)});
 s.write(Buffer.concat([marker(body.length),body]));const result=await reply;s.destroy();
 assert.equal(result.readUInt32BE(0),0x12345678);assert.equal(result.readUInt32BE(20),expectedAccept);return result.subarray(24);
}
async function staleDirectoryReplies(stale, rootHandle, fileHandle) {
 const name = opaque(Buffer.from('missing'));
 const dir = Buffer.concat([opaque(stale), name]);
 const live = Buffer.concat([opaque(rootHandle), name]);
 const attrs = words(0,0,0,0,0,0);
 // A well-formed stale request returns NFS3ERR_STALE and absent optional attributes.
 for (const [proc, args, absent] of [
  [3, dir, 1], [8, Buffer.concat([dir,words(0),attrs]), 2],
  [9, Buffer.concat([dir,attrs]), 2], [10, Buffer.concat([dir,attrs,name]), 2],
  [12, dir, 2], [13, dir, 2], [14, Buffer.concat([dir,live]), 4],
  [14, Buffer.concat([live,dir]), 4], [15, Buffer.concat([opaque(fileHandle),dir]), 3],
  [18, opaque(stale), 1], [19, opaque(stale), 1], [20, opaque(stale), 1]
 ]) {
  const reply = await rpc(nfsPort,100003,3,proc,args);
  assert.deepStrictEqual(reply, words(70,...Array(absent).fill(0)), 'stale procedure ' + proc);
 }
 // Truncated arguments must still be rejected by the RPC decoder.
 await rpc(nfsPort,100003,3,3,opaque(stale),4);
}

async function listNames(handle, plus) {
 let cookie = Buffer.alloc(8), verifier = Buffer.alloc(8);
 const names = [];
 for (;;) {
  const args = Buffer.concat([opaque(handle),cookie,verifier,plus ? words(4096,8192) : words(4096)]);
  const reply = await rpc(nfsPort,100003,3,plus ? 17 : 16,args);
  let pos = 0;
  function word() { const n = reply.readUInt32BE(pos); pos += 4; return n; }
  function skipAttributes() { if (word()) pos += 84; }
  function bytes() { const length = word(), start = pos; pos += (length+3) & ~3; return reply.subarray(start,start+length); }
  assert.equal(word(),0);
  skipAttributes();
  verifier = reply.subarray(pos,pos+8); pos += 8;
  const previous = cookie;
  while (word()) {
   pos += 8; // fileid
   names.push(bytes().toString());
   cookie = reply.subarray(pos,pos+8); pos += 8;
   if (plus) { skipAttributes(); if (word()) bytes(); }
  }
  if (word()) return names.filter(name => name !== '.' && name !== '..').sort();
  assert(!cookie.equals(previous), 'directory cookie did not advance');
 }
}

async function longDirectory(parentHandle, parentPath) {
 const dirs = [], files = [];
 let handle = parentHandle, directory = parentPath;
 const names = ['z'.repeat(200), ...Array.from({length:14}, (_,i) => 'entry-' + i)];
 try {
  while (directory.length < 875) {
   const component = 'd'.repeat(Math.min(180, 875-directory.length));
   directory = path.join(directory,component);
   fs.mkdirSync(directory);
   dirs.push(directory);
   const child = await rpc(nfsPort,100003,3,3,Buffer.concat([opaque(handle),opaque(Buffer.from(component))]));
   assert.equal(child.readUInt32BE(0),0);
   handle = child.subarray(8,8+child.readUInt32BE(4));
  }
  assert(path.join(directory,names[0]).length > 1024);
  for (const name of names) {
   const file = path.join(directory,name);
   fs.writeFileSync(file,'x',{flag:'wx'});
   files.push(file);
  }
  for (const plus of [false,true]) assert.deepStrictEqual(await listNames(handle,plus),names.slice().sort());
 } finally {
  for (const file of files) fs.unlinkSync(file);
  for (const dir of dirs.reverse()) fs.rmdirSync(dir);
 }
}

async function nfsRead(filename,expected,listingName) {
 const port=await rpc(portmapPort,100000,2,3,words(100005,3,6,0));assert.equal(port.readUInt32BE(0),mountPort);
 const mount=await rpc(mountPort,100005,3,1,opaque(Buffer.from('/test')));assert.equal(mount.readUInt32BE(0),0);
 const rootHandle=mount.subarray(8,8+mount.readUInt32BE(4));
 for(const name of ['..','../outside','..\\outside','C:escape']) {
  await rpc(nfsPort,100003,3,3,Buffer.concat([opaque(rootHandle),opaque(Buffer.from(name))]),4);
 }
 const lookup=await rpc(nfsPort,100003,3,3,Buffer.concat([opaque(rootHandle),opaque(Buffer.from(filename))]));
 assert.equal(lookup.readUInt32BE(0),0);let fileHandle=lookup.subarray(8,8+lookup.readUInt32BE(4));
 const read=await rpc(nfsPort,100003,3,6,Buffer.concat([opaque(fileHandle),words(0,0,4096)]));
 assert.equal(read.readUInt32BE(0),0);let pos=4;const hasAttributes=read.readUInt32BE(pos);pos+=4;if(hasAttributes)pos+=84;
 const count=read.readUInt32BE(pos);const length=read.readUInt32BE(pos+8);assert.equal(count,expected.length);assert.equal(length,expected.length);
 assert.deepEqual(read.subarray(pos+12,pos+12+length),expected);
 const fixture=path.join(path.resolve(__dirname,'..'),'build-codex',filename);
 const moved=fixture+'.old';
 fs.renameSync(fixture,moved);
 try {
  fs.writeFileSync(fixture,expected,{flag:'wx'});
  const staleSetattr=await rpc(nfsPort,100003,3,2,Buffer.concat([opaque(fileHandle),words(0,0,0,1,0,0,0,0,0)]));
  assert.equal(staleSetattr.readUInt32BE(0),70);
  assert.deepEqual(fs.readFileSync(fixture),expected);
  const replacement=await rpc(nfsPort,100003,3,3,Buffer.concat([opaque(rootHandle),opaque(Buffer.from(filename))]));
  assert.equal(replacement.readUInt32BE(0),0);
  const replacementHandle=replacement.subarray(8,8+replacement.readUInt32BE(4));
  assert(!fileHandle.equals(replacementHandle),'replacement reused the old file handle');
  const staleRead=await rpc(nfsPort,100003,3,6,Buffer.concat([opaque(fileHandle),words(0,0,4096)]));
  assert.equal(staleRead.readUInt32BE(0),70);
  const replacementRead=await rpc(nfsPort,100003,3,6,Buffer.concat([opaque(replacementHandle),words(0,0,4096)]));
  assert.equal(replacementRead.readUInt32BE(0),0);
  fileHandle=replacementHandle;
 } finally { fs.unlinkSync(moved); }
 const invalidOffset=await rpc(nfsPort,100003,3,7,Buffer.concat([opaque(fileHandle),words(0xffffffff,0xffffffff,1,2),opaque(Buffer.from('!'))]));
 assert.equal(invalidOffset.readUInt32BE(0),22);
 for(const stable of [2,0]) {
  const write=await rpc(nfsPort,100003,3,7,Buffer.concat([opaque(fileHandle),words(0,0,1,stable),opaque(expected.subarray(0,1))]));
  assert.equal(write.readUInt32BE(0),0);
 }
 const commit=await rpc(nfsPort,100003,3,21,Buffer.concat([opaque(fileHandle),words(0,0,0)]));
 assert.equal(commit.readUInt32BE(0),0);
 const setattr=await rpc(nfsPort,100003,3,2,Buffer.concat([opaque(fileHandle),words(0,0,0,1,0,expected.length-1,0,0,0)]));
 assert.equal(setattr.readUInt32BE(0),0);
 assert.deepEqual(fs.readFileSync(fixture),expected.subarray(0,expected.length-1));
 fs.writeFileSync(fixture,expected);
 const largeSetattr=await rpc(nfsPort,100003,3,2,Buffer.concat([opaque(fileHandle),words(0,0,0,1,0xffffffff,0xffffffff,0,0,0)]));
 assert.equal(largeSetattr.readUInt32BE(0),22);
 assert.deepEqual(fs.readFileSync(path.join(path.resolve(__dirname,'..'),'build-codex',filename)),expected);
 const forged=Buffer.from(fileHandle);forged[4]=1;
 await rpc(nfsPort,100003,3,21,Buffer.concat([opaque(forged),words(0,0,0)]),4);
 for(const length of [0,1,63,65]) await rpc(nfsPort,100003,3,1,opaque(Buffer.alloc(length)),4);
 const stale=Buffer.alloc(64);stale.writeUInt32LE(0xffffffff,0);
 await staleDirectoryReplies(stale,rootHandle,fileHandle);
 for(const procedure of [16,17]) {
  const args=Buffer.concat([opaque(stale),words(0,0,0,0,4096),...(procedure===17?[words(8192)]:[])]);
  const reply=await rpc(nfsPort,100003,3,procedure,args);
  assert.equal(reply.readUInt32BE(0),70);assert.equal(reply.readUInt32BE(4),0);
 }
 const dirArgs=Buffer.concat([opaque(rootHandle),words(0,0,0,0,4096)]);
 const plusArgs=Buffer.concat([opaque(rootHandle),words(0,0,0,0,4096,8192)]);
 for(let i=0;i<20;i++) {
  const [dir,plus]=await Promise.all([rpc(nfsPort,100003,3,16,dirArgs),rpc(nfsPort,100003,3,17,plusArgs)]);
  assert.equal(dir.readUInt32BE(0),0);assert.equal(plus.readUInt32BE(0),0);
 }
 const child=await rpc(nfsPort,100003,3,3,Buffer.concat([opaque(rootHandle),opaque(Buffer.from(listingName))]));
 assert.equal(child.readUInt32BE(0),0);const dirHandle=child.subarray(8,8+child.readUInt32BE(4));
 await longDirectory(dirHandle,path.join(path.dirname(fixture),listingName));
 const created=await rpc(nfsPort,100003,3,8,Buffer.concat([opaque(dirHandle),opaque(Buffer.from('created-file')),words(0,0,0,0,0,0,0)]));
 assert.equal(created.readUInt32BE(0),0);
 const listing=Buffer.concat([opaque(dirHandle),words(0,0,0,0,4096)]);
 const listingPlus=Buffer.concat([opaque(dirHandle),words(0,0,0,0,4096,8192)]);
 const name=s=>opaque(Buffer.from(s));
 const [dir,plus,rename,remove]=await Promise.all([
  rpc(nfsPort,100003,3,16,listing),rpc(nfsPort,100003,3,17,listingPlus),
  rpc(nfsPort,100003,3,14,Buffer.concat([opaque(dirHandle),name('rename-me'),opaque(dirHandle),name('renamed')])),
  rpc(nfsPort,100003,3,12,Buffer.concat([opaque(dirHandle),name('remove-me')]))]);
 for(const result of [dir,plus,rename,remove]) assert.equal(result.readUInt32BE(0),0);
 const repeat=await rpc(nfsPort,100003,3,17,listingPlus);assert.equal(repeat.readUInt32BE(0),0);
}
async function main() {
 const root=path.resolve(__dirname,'..');
 const inUse=await new Promise(resolve=>{const s=net.createConnection(portmapPort,'127.0.0.1');s.once('connect',()=>{s.destroy();resolve(true)});s.once('error',()=>resolve(false))});
 if(inUse) throw new Error(`TCP port ${portmapPort} is already in use`);
 const filename=`nfs-smoke-${process.pid}.txt`, expected=Buffer.from('NFSv3 read smoke test\n');
 const fixture=path.join(root,'build-codex',filename);fs.writeFileSync(fixture,expected,{flag:'wx'});
 const listing=fs.mkdtempSync(path.join(root,'build-codex','listing-'));
 const entries=['rename-me','remove-me','renamed','created-file','a'.repeat(200),...Array.from({length:16},(_,i)=>`file-${i}`)];
 for(const entry of entries.filter(n=>n!=='renamed'&&n!=='created-file')) fs.writeFileSync(path.join(listing,entry),'x',{flag:'wx'});
 const executable=process.env.CODEX_TEST_SERVER_EXE || path.join(root,'build-codex/out/WinNFSd.exe');
 const exportPath=process.env.CODEX_TEST_EXPORT_PATH || path.join(root,'build-codex');
 const child=spawn(executable,['-addr','127.0.0.1',exportPath,'/test'],{stdio:['pipe','ignore','ignore']});
 try {
  let ready=false; for(let i=0;i<50;i++){if(child.exitCode!==null) throw new Error('server exited '+child.exitCode);try{const s=net.createConnection(portmapPort,'127.0.0.1');await new Promise((r,j)=>{s.once('connect',r);s.once('error',j)});s.destroy();ready=true;break}catch(e){await delay(100)}}
  assert(ready,'server did not listen');
  await tcp([record]); await tcp([record.subarray(0,2),record.subarray(2)]);
  const nextRecord = Buffer.from(record);
  nextRecord.writeUInt32BE(0x12345679, 4);
  await tcp([Buffer.concat([record, nextRecord])], false, [0x12345678, 0x12345679]);
  await tcp([marker(20,false),call.subarray(0,20),marker(20),call.subarray(20)]);
  await tcp([marker(1024*1024+1)],true);
  const interrupted=net.createConnection(portmapPort,'127.0.0.1');
  await new Promise((resolve,reject)=>{interrupted.once('connect',resolve);interrupted.once('error',reject)});
  interrupted.write(record.subarray(0,12)); interrupted.destroy();
  await delay(100); await tcp([record]);
  for(let i=0;i<30;i++) await tcp([record]);
  for(let i=0;i<30;i++) {
   const s=net.createConnection(portmapPort,'127.0.0.1');
   await new Promise((resolve,reject)=>{s.once('connect',resolve);s.once('error',reject)});
   s.write(record.subarray(0,12)); s.resetAndDestroy();
  }
  await delay(300);
  const cpu=()=>Number(execFileSync('powershell.exe',['-NoProfile','-Command',`(Get-Process -Id ${child.pid}).CPU`],{encoding:'utf8',windowsHide:true}).trim());
  const before=cpu(); await delay(2000); const elapsed=cpu()-before;
  assert(elapsed < 1, `excessive CPU after disconnect: ${elapsed.toFixed(3)}s`);
  await udp();
  await nfsRead(filename,expected,path.basename(listing));
  console.log(`RPC TCP/UDP, MOUNT, NFSv3 LOOKUP/READ/READDIR/READDIRPLUS, long paths, stale directories, invalid handles and reconnects passed; CPU after RST: ${elapsed.toFixed(3)}s over 2s`);
 } finally {child.kill();fs.unlinkSync(fixture);for(const entry of entries){const file=path.join(listing,entry);if(fs.existsSync(file))fs.unlinkSync(file)}fs.rmdirSync(listing);}
}
main().catch(e=>{console.error(e);process.exitCode=1});
