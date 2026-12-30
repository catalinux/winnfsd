const portOffset = Number(process.env.WINNFSD_TEST_PORT_OFFSET || 0);
const portmapPort = 111 + portOffset, mountPort = 1058 + portOffset, nfsPort = 2049 + portOffset;
const net = require('net');
const dgram = require('dgram');
const { spawn, execFileSync } = require('child_process');
const { once } = require('events');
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
  const send=once(s,'connect').then(async ()=>{
    for (const part of parts) {
      if (s.destroyed) break;
      s.write(part);
      await delay(20);
    }
  });
  let out;
  try { [out]=await Promise.all([result,send]); }
  finally { s.destroy(); }
  if (reject) assert.equal(out.length,0,'unexpected response to rejected TCP record');
  else {
    assert.equal(out.length, expectedXids.length * replySize);
    expectedXids.forEach((xid, index) => {
      const offset = index * replySize;
      assert.equal(out.readUInt32BE(offset), 0x80000018);
      assert.equal(out.readUInt32BE(offset + 4), xid);
      assert.equal(out.readUInt32BE(offset + 24), 0);
    });
  }
}
async function udpExchange(port,body) {
 const s=dgram.createSocket('udp4');
 let deadline;
 try {
  const result=new Promise((resolve,reject)=>{
   deadline=setTimeout(()=>reject(new Error('UDP timeout')),3000);
   s.once('message',(msg,peer)=>{
    if (peer.address!=='127.0.0.1' || peer.port!==port) reject(new Error('unexpected UDP peer'));
    else resolve(msg);
   });
   s.once('error',reject);
  });
  s.send(body,port,'127.0.0.1');
  return await result;
 } finally {
  clearTimeout(deadline);
  s.close();
 }
}
const words = (...values) => {const b=Buffer.alloc(values.length*4);values.forEach((v,i)=>b.writeUInt32BE(v>>>0,i*4));return b};
const opaque = data => Buffer.concat([words(data.length),data,Buffer.alloc((4-data.length%4)%4)]);
function rpcOver(exchange) {
 return async (port,prog,vers,proc,args,expectedAccept=0)=>{
  const body=Buffer.concat([words(0x12345678,0,2,prog,vers,proc,0,0,0,0),args]);
  const result=await exchange(port,body);
  assert.deepStrictEqual(result.subarray(0,24),words(0x12345678,1,0,0,0,expectedAccept),
                         'RPC reply for program '+prog+' procedure '+proc);
  return result.subarray(24);
 };
}
const rpc=rpcOver(tcpExchange), udpRpc=rpcOver(udpExchange);

async function tcpExchange(port,body) {
 const procedure=body.length>=24
  ? `program ${body.readUInt32BE(12)} v${body.readUInt32BE(16)}, procedure ${body.readUInt32BE(20)}`
  : 'short RPC header';
 const s=net.createConnection(port,'127.0.0.1');
 const deadline=setTimeout(()=>s.destroy(new Error(`RPC timeout on port ${port}, ${procedure}`)),3000);
 try {
  s.write(Buffer.concat([marker(body.length),body]));
  const fragments=[];
  let pending=Buffer.alloc(0), size=0;
  for await (const chunk of s) {
   pending=Buffer.concat([pending,chunk]);
   while (pending.length >= 4) {
    const header=pending.readUInt32BE(0), length=header&0x7fffffff;
    assert(length <= 1024*1024-size,'oversized RPC reply');
    if (pending.length < 4+length) break;
    fragments.push(pending.subarray(4,4+length));
    pending=pending.subarray(4+length);
    size+=length;
    if (header >>> 31) {
     assert.equal(pending.length,0,'unexpected bytes after RPC reply');
     return Buffer.concat(fragments,size);
    }
   }
  }
  throw new Error('RPC closed before the last fragment');
 } finally {
  clearTimeout(deadline);
  s.destroy();
 }
}
async function checkPortmap() {
 const services=[[100000,2,portmapPort],[100003,3,nfsPort],[100005,1,mountPort],[100005,3,mountPort]];
 for (const send of [rpc,udpRpc]) {
  const dump=await send(portmapPort,100000,2,4,Buffer.alloc(0));
  const mappings=[];
  let pos=0;
  while (dump.readUInt32BE(pos)) {
   assert.equal(dump.readUInt32BE(pos),1);
   mappings.push(dump.subarray(pos+4,pos+20).toString('hex'));
   pos+=20;
  }
  assert.equal(pos+4,dump.length);
  const expected=[];
  for (const [prog,vers,port] of services) for (const proto of [6,17]) {
   expected.push(words(prog,vers,proto,port).toString('hex'));
   const reply=await send(portmapPort,100000,2,3,words(prog,vers,proto,0));
   assert.deepStrictEqual(reply,words(port),'GETPORT '+[prog,vers,proto]);
  }
  assert.deepStrictEqual(mappings.sort(),expected.sort(),'DUMP registered listeners');
  for (const query of [[100004,3,6],[100003,4,6],[100003,3,99]]) {
   assert.deepStrictEqual(await send(portmapPort,100000,2,3,words(...query,0)),words(0));
  }
  await send(portmapPort,100000,2,3,words(100003,3),4);
 }
 console.log('PASS TCP/UDP portmap DUMP matches GETPORT and configured ports');
}

async function checkMountRecords(exportPath) {
 const root=opaque(Buffer.from('/test'));
 const client=opaque(Buffer.from('127.0.0.1'));
 const record=name=>Buffer.concat([words(1),client,name]);
 for (const send of [rpc,udpRpc]) for (const version of [1,3]) {
  const call=(proc,args=Buffer.alloc(0))=>send(mountPort,100005,version,proc,args);
  const dump=async (...paths)=>{
   const payload=await call(2);
   assert.deepStrictEqual(payload,Buffer.concat([...paths.map(record),words(0)]));
   return payload.length;
  };
  assert.deepStrictEqual(await call(4),Buffer.alloc(0));
  assert.notEqual((await call(1,opaque(Buffer.from('/missing')))).readUInt32BE(0),0);
  await dump();
  for (const name of [root,opaque(Buffer.from('/test/'))]) {
   assert.equal((await call(1,name)).readUInt32BE(0),0);
  }
  await dump(root);
  const dir=fs.mkdtempSync(path.join(exportPath,'umnt-'));
  const sub=opaque(Buffer.from('/test/'+path.basename(dir)));
  assert.equal((await call(1,sub)).readUInt32BE(0),0);
  await dump(root,sub);
  fs.rmdirSync(dir);
  for (let i=0;i<2;++i) {
   assert.deepStrictEqual(await call(3,sub),Buffer.alloc(0));
   await dump(root);
  }
  assert.deepStrictEqual(await call(4),Buffer.alloc(0));
  await dump();
  // Distinct paths outlive host-side removal until the client unmounts.
  const retained=[];
  for (let i=0;i<32;i++) {
   const name='retained-'+String(i).padStart(2,'0');
   const dir=path.join(exportPath,name);
   fs.mkdirSync(dir);
   const encoded=opaque(Buffer.from('/test/'+name));
   assert.equal((await call(1,encoded)).readUInt32BE(0),0);
   fs.rmdirSync(dir);
   retained.push(encoded);
   if (retained.length===8 || retained.length===32) {
    const bytes=await dump(...retained);
    console.log('MOUNT DUMP',send===rpc?'TCP':'UDP','v'+version,'pairs',retained.length,'XDR bytes',bytes);
   }
  }
  await call(4);
  await dump();
 }
 console.log('PASS TCP/UDP MOUNT v1/v3 DUMP, duplicate MNT, UMNT after removal and UMNTALL');
}

async function checkReset(child,filename,expected) {
 const root=await mountExport();
 const handle=await lookupFile(root,filename);
 await checkFileImage(handle,expected);
 for (const send of [rpc,udpRpc]) {
  // Wait for the console acknowledgement so a slow stdin reader cannot give a false pass.
  await new Promise((resolve,reject)=>{
   let output='';
   function received(data) {
    output+=data;
    if (output.includes('NFS service reset')) finish();
   }
   function finish(error) {
    clearTimeout(timer);
    child.stdout.off('data',received);
    if (error) reject(error); else resolve();
   }
   const timer=setTimeout(()=>finish(new Error('reset acknowledgement timeout')),3000);
   child.stdout.on('data',received);
   child.stdin.write('reset\n');
  });
  await send(nfsPort,100003,3,0,Buffer.alloc(0));
  const mounts=await send(mountPort,100005,3,2,Buffer.alloc(0));
  assert.deepStrictEqual(mounts,Buffer.concat([words(1),opaque(Buffer.from('127.0.0.1')),
                                               opaque(Buffer.from('/test')),words(0)]),'reset preserved mount');
  const attrs=await send(nfsPort,100003,3,1,opaque(handle));
  assert.deepStrictEqual(attrs.subarray(16,24),words(1000,1001),'reset preserved UID/GID');
  await checkFileImage(handle,expected,send);
  assert.deepStrictEqual(await mountExport(),root);
 }
 console.log('PASS repeated reset preserves existing handles and NFS service over TCP/UDP');
}

async function checkVersions() {
 const xid=0x789abcde;
 for (const exchange of [tcpExchange,udpExchange]) {
  const call=(version,nfs,proc)=>exchange(nfsPort,words(xid,0,version,100003,nfs,proc,0,0,0,0));
  const denied=words(xid,1,1,0,2,2); // MSG_DENIED, RPC_MISMATCH
  assert.deepStrictEqual(await call(1,3,0),denied);
  assert.deepStrictEqual(await exchange(nfsPort,words(xid,0,4)),denied,'unknown RPC layout');
  assert.deepStrictEqual(await exchange(nfsPort,words(xid,0,2)),words(xid,1,0,0,0,4),'truncated RPC v2');
  for (const version of [2,4]) {
   assert.deepStrictEqual(await call(2,version,0),words(xid,1,0,0,0,2,3,3),'PROG_MISMATCH');
  }
  for (const [port,prog,versions,low,high] of [
   [mountPort,100005,[0,2,4],1,3], [portmapPort,100000,[1,3,4],2,2]
  ]) {
   for (const version of versions) {
    // Both NULL and a procedure with arguments must reject the version before dispatch.
    for (const proc of [0,3]) {
     const reply=await exchange(port,words(xid,0,2,prog,version,proc,0,0,0,0));
     assert.deepStrictEqual(reply,words(xid,1,0,0,0,2,low,high),'PROG_MISMATCH '+[prog,version,proc]);
    }
   }
  }
  assert.deepStrictEqual(await call(2,3,99),words(xid,1,0,0,0,3),'PROC_UNAVAIL');
  assert.deepStrictEqual(await call(2,3,0),words(xid,1,0,0,0,0),'NFSv3 NULL');
 }
 console.log('PASS TCP/UDP RPC_MISMATCH, NFS/MOUNT/PORTMAP PROG_MISMATCH, PROC_UNAVAIL and NFSv3 NULL');
}

async function checkAccess(root,file,fixture) {
 for (const send of [rpc,udpRpc]) {
  async function check(handle,type,requested,expected) {
   const reply=await send(nfsPort,100003,3,4,Buffer.concat([opaque(handle),words(requested)]));
   assert.deepStrictEqual(reply.subarray(0,12),words(0,1,type),'ACCESS status and attributes');
   assert.deepStrictEqual(reply.subarray(92),words(expected),'ACCESS grant for '+requested.toString(16));
  }
  await check(root,2,0xffffffff,0x1f);
  await check(file,1,0xffffffff,0x3d);
  await check(file,1,0x80000002,0);
  await check(file,1,0x08,0x08);
  fs.chmodSync(fixture,0o444);
  try {
   await check(file,1,0x0d,1);
   await check(file,1,0x0c,0);
  } finally {
   fs.chmodSync(fixture,0o666);
  }
  await check(file,1,0x0d,0x0d);
 }
 console.log('PASS TCP/UDP ACCESS file, directory, unknown bits and read-only recovery');
}

async function checkNfsReplies(root,file) {
 const where=Buffer.concat([opaque(root),opaque(Buffer.from('unused-fifo'))]);
 const fifo=Buffer.concat([where,words(7,0,0,0,0,0,0)]); // NF3FIFO, no attributes set
 const name=opaque(Buffer.from('child'));
 const badParent=Buffer.concat([opaque(file),name]);
 const attrs=words(0,0,0,0,0,0);
 for (const send of [rpc,udpRpc]) {
  const range=Buffer.concat([opaque(root),words(0,0,1)]);
  const readDir=await send(nfsPort,100003,3,6,range);
  assert.deepStrictEqual(readDir.subarray(0,12),words(22,1,2),'READ directory: INVAL and attributes');
  assert.equal(readDir.length,92);
  const writeDir=await send(nfsPort,100003,3,7,Buffer.concat([range,words(2),opaque(Buffer.from('x'))]));
  assert.deepStrictEqual(writeDir,words(22,0,0),'WRITE directory: INVAL and empty WCC');

  // Invalid attribute/guard discriminants must fail at RPC level, even on a live handle.
  for (const value of [2,0xffffffff]) {
   for (const index of [0,1,2,3,6]) {
    const fields=[0,0,0,0,0,0,0];
    fields[index]=value;
    const body=await send(nfsPort,100003,3,2,Buffer.concat([opaque(file),words(...fields)]),4);
    assert.equal(body.length,0,'SETATTR GARBAGE_ARGS has no NFS result');
   }
  }
  const invalidAttrs=words(2,0,0,0,0,0);
  for (const [proc,how] of [[8,words(1)],[9,Buffer.alloc(0)]]) {
   const body=await send(nfsPort,100003,3,proc,Buffer.concat([where,how,invalidAttrs]),4);
   assert.equal(body.length,0,'invalid create attributes must fail before applying changes');
  }
  const missing=await send(nfsPort,100003,3,3,where);
  assert.equal(missing.readUInt32BE(0),2,'invalid CREATE/MKDIR left no entry');
  const emptyLink=await send(nfsPort,100003,3,10,Buffer.concat([where,attrs,words(0)]));
  assert.equal(emptyLink.length,120,'SYMLINK failure includes both directory snapshots');
  assert.deepStrictEqual(emptyLink.subarray(0,8),words(22,1),'empty SYMLINK target and pre-op attributes');
  assert.deepStrictEqual(emptyLink.subarray(32,40),words(1,2),'SYMLINK post-op directory attributes');
  assert.equal(emptyLink.readBigUInt64BE(88),missing.readBigUInt64BE(60),'same parent as LOOKUP');
  // A live regular file is not a directory. Keep STALE for invalid handles.
  const lookup=await send(nfsPort,100003,3,3,badParent);
  assert.deepStrictEqual(lookup.subarray(0,12),words(20,1,1),'LOOKUP NOTDIR and parent attributes');
  assert.equal(lookup.length,92);
  for (const [proc,args,absent] of [
   [8,Buffer.concat([badParent,words(0),attrs]),2], [9,Buffer.concat([badParent,attrs]),2],
   [10,Buffer.concat([badParent,attrs,name]),2], [12,badParent,2], [13,badParent,2],
   [14,Buffer.concat([badParent,where]),4], [14,Buffer.concat([where,badParent]),4],
   [15,Buffer.concat([opaque(file),badParent]),3]
  ]) {
   const reply=await send(nfsPort,100003,3,proc,args);
   assert.deepStrictEqual(reply,words(20,...Array(absent).fill(0)),'NOTDIR procedure '+proc);
  }
  await send(nfsPort,100003,3,9,badParent,4); // Still decode the missing attributes.
  const tooLong=Buffer.concat([opaque(root),opaque(Buffer.alloc(256,0x78))]);
  const limit=Buffer.concat([opaque(root),opaque(Buffer.alloc(255,0x78))]);
  const atLimit=await send(nfsPort,100003,3,3,limit);
  assert.equal(atLimit.readUInt32BE(0),2,'255-byte name accepted for lookup');
  for (const [proc,args,absent] of [
   [3,tooLong,1], [8,Buffer.concat([tooLong,words(1),attrs]),2],
   [9,Buffer.concat([tooLong,attrs]),2], [10,Buffer.concat([tooLong,attrs,name]),2],
   [10,Buffer.concat([where,attrs,opaque(Buffer.alloc(1025,0x78))]),2],
   [11,Buffer.concat([tooLong,words(7),attrs]),2],
   [12,tooLong,2], [13,tooLong,2],
   [14,Buffer.concat([tooLong,where]),4], [14,Buffer.concat([where,tooLong]),4],
   [15,Buffer.concat([opaque(file),tooLong]),3]
  ]) {
   const reply=await send(nfsPort,100003,3,proc,args);
   assert.deepStrictEqual(reply,words(63,...Array(absent).fill(0)),'NAMETOOLONG procedure '+proc);
  }
  await send(nfsPort,100003,3,3,tooLong.subarray(0,-1),4);
  const padded=Buffer.concat([opaque(root),opaque(Buffer.alloc(257,0x78))]);
  await send(nfsPort,100003,3,3,padded.subarray(0,-1),4);
  await send(nfsPort,100003,3,9,tooLong,4); // Missing trailing attributes.
  await send(nfsPort,100003,3,14,Buffer.concat([tooLong,where.subarray(0,-1)]),4);
  console.log('PASS filename boundary: 255 accepted, 256 NAMETOOLONG, truncated XDR GARBAGE_ARGS');
  const mknod=await send(nfsPort,100003,3,11,fifo);
  assert.deepStrictEqual(mknod,words(10004,0,0),'MKNOD NOTSUPP and empty directory WCC');
  await send(nfsPort,100003,3,11,fifo.subarray(0,-4),4);

  const link=await send(nfsPort,100003,3,5,opaque(file));
  assert.deepStrictEqual(link.subarray(0,12),words(22,1,1),'READLINK regular file: INVAL and attributes');
  assert.equal(link.length,92,'READLINK error has no target');

  for (const [handle,type] of [[root,2],[file,1]]) {
   const conf=await send(nfsPort,100003,3,20,opaque(handle));
   assert.deepStrictEqual(conf.subarray(0,12),words(0,1,type),'PATHCONF preserves object type');
   assert.deepStrictEqual(conf.subarray(92),words(1023,255,1,1,1,1),'PATHCONF limits and flags');
   const stat=await send(nfsPort,100003,3,18,opaque(handle));
   assert.deepStrictEqual(stat.subarray(0,12),words(0,1,type),'FSSTAT preserves object type');
   assert.equal(stat.length,144,'FSSTAT result size');
   assert(stat.readBigUInt64BE(92)>0n,'FSSTAT volume size');
   assert(stat.readBigUInt64BE(108)<=stat.readBigUInt64BE(100),'available bytes exceed free bytes');
  }
 }
 console.log('PASS TCP/UDP READ/WRITE directory INVAL, XDR booleans, NOTDIR, MKNOD, READLINK and FSSTAT');
}

async function staleDirectoryReplies(stale, rootHandle, fileHandle) {
 const name = opaque(Buffer.from('missing'));
 const dir = Buffer.concat([opaque(stale), name]);
 const live = Buffer.concat([opaque(rootHandle), name]);
 const attrs = words(0,0,0,0,0,0);
 // A well-formed stale request returns NFS3ERR_STALE and absent optional attributes.
 for (const [proc, args, absent] of [
  [3, dir, 1], [5, opaque(stale), 1], [8, Buffer.concat([dir,words(0),attrs]), 2],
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

async function directoryPage(handle, plus, {cookie=0n, verifier=Buffer.alloc(8),
                                            count=4096, maxcount=8192, status=0}={}) {
 const token=Buffer.alloc(8);
 token.writeBigUInt64BE(cookie);
 const budgets=plus ? words(count,maxcount) : words(count);
 const args=Buffer.concat([opaque(handle),token,verifier,budgets]);
 const reply=await rpc(nfsPort,100003,3,plus ? 17 : 16,args);
 let pos=0, directoryBytes=0;
 function word() { const n=reply.readUInt32BE(pos); pos+=4; return n; }
 function skipAttributes() { if (word()) pos+=84; }
 function bytes() { const length=word(), start=pos; pos+=(length+3)&~3; return reply.subarray(start,start+length); }
 assert.equal(word(),status);
 const hasDirectoryAttrs=word();
 if (hasDirectoryAttrs) pos+=84;
 if (status) { assert.equal(pos,reply.length,'error reply contains a success body'); return; }
 assert(reply.length-4 <= (plus ? maxcount : count),'XDR result exceeds reply budget');
 verifier=reply.subarray(pos,pos+8);
 pos+=8;
 const names=[];
 let hasHandle=false;
 while (word()) {
  const start=pos-4;
  pos+=8; // fileid
  names.push(bytes().toString());
  const next=reply.readBigUInt64BE(pos);
  pos+=8;
  assert(next > cookie,'directory cookie did not advance');
  cookie=next;
  directoryBytes+=pos-start;
  if (plus) {
   skipAttributes();
   if (word()) { assert.equal(bytes().length,64); hasHandle=true; }
  }
 }
 const eof=!!word();
 assert.equal(pos,reply.length);
 if (plus) assert(directoryBytes <= count,'directory data exceeds dircount');
 assert(eof || names.length > 0,'successful non-final page must make progress');
 return {names,cookie,verifier,eof,hasHandle,hasDirectoryAttrs,bytes:reply.length-4};
}

async function listNames(handle, plus, budgets={}) {
 let page={};
 const names=[];
 for (let pages=0;pages<100;pages++) {
  page=await directoryPage(handle,plus,{...budgets,cookie:page.cookie,verifier:page.verifier});
  names.push(...page.names);
  if (page.eof) return names.filter(name => name !== '.' && name !== '..').sort();
 }
 throw new Error('fixture listing did not reach EOF within 100 pages');
}

async function checkDirectoryPages(handle, regularFile, directory) {
 for (const plus of [false,true]) {
  const first=await directoryPage(handle,plus);
  assert(first.names.length > 10 && !first.eof,'expected a budget-sized first page and a continuation');
  if (plus) assert(first.hasHandle,'normal READDIRPLUS budget should include handles');
  const continuation={cookie:first.cookie,verifier:first.verifier};
  const invalidVerifier=Buffer.from(first.verifier);
  invalidVerifier[0]^=1;
  await directoryPage(handle,plus,{...continuation,verifier:invalidVerifier,status:10003});
  await directoryPage(handle,plus,{...continuation,cookie:0xffffffffffffffffn,status:10003});
  await directoryPage(handle,plus,{count:0,maxcount:8192,status:10005});
  await directoryPage(regularFile,plus,{status:20});

  const firstNameBytes=24+((Buffer.byteLength(first.names[0])+3)&~3);
  const minimum=(4+8+4+4)+firstNameBytes+(plus ? 8 : 0);
  const exact=minimum+84;
  const one=await directoryPage(handle,plus,{count:plus ? firstNameBytes : exact,maxcount:exact});
  assert.equal(one.bytes,exact);
  assert(one.hasDirectoryAttrs);
  assert.deepEqual(one.names,[first.names[0]]);
  if (plus) assert(!one.hasHandle,'optional file handle should be omitted at the boundary');
  const slim=await directoryPage(handle,plus,{count:plus ? firstNameBytes : minimum,maxcount:minimum});
  assert.equal(slim.bytes,minimum);
  assert(!slim.hasDirectoryAttrs && !slim.hasHandle);
  assert.deepEqual(slim.names,one.names);
  await directoryPage(handle,plus,{count:plus ? firstNameBytes : minimum-1,maxcount:minimum-1,status:10005});

  let tail=first;
  for (let pages=0;!tail.eof && pages<100;pages++) {
   tail=await directoryPage(handle,plus,{cookie:tail.cookie,verifier:tail.verifier});
  }
  assert(tail.eof,'fixture listing did not reach EOF within 100 pages');
  const atEof=await directoryPage(handle,plus,{cookie:tail.cookie,verifier:tail.verifier,count:plus ? 0 : 20,maxcount:20});
  assert(atEof.eof && !atEof.hasDirectoryAttrs);
  assert.equal(atEof.bytes,20);
  assert.deepEqual(atEof.names,[]);

  const changed=path.join(directory,'changed-between-pages');
  const renamed=changed+'-renamed';
  fs.writeFileSync(changed,'new',{flag:'wx'});
  try {
   await directoryPage(handle,plus,{...continuation,status:10003});
   const beforeRename=await directoryPage(handle,plus);
   fs.renameSync(changed,renamed);
   await directoryPage(handle,plus,{cookie:beforeRename.cookie,verifier:beforeRename.verifier,status:10003});
   const beforeRemove=await directoryPage(handle,plus);
   fs.unlinkSync(renamed);
   await directoryPage(handle,plus,{cookie:beforeRemove.cookie,verifier:beforeRemove.verifier,status:10003});
  } finally {
   if (fs.existsSync(changed)) fs.unlinkSync(changed);
   if (fs.existsSync(renamed)) fs.unlinkSync(renamed);
  }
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
  for (const plus of [false,true]) {
   assert.deepStrictEqual(await listNames(handle,plus,{count:plus ? 240 : 336,maxcount:336}),names.slice().sort());
  }
 } finally {
  for (const file of files) fs.unlinkSync(file);
  for (const dir of dirs.reverse()) fs.rmdirSync(dir);
 }
}

async function mountExport(alias='/test') {
 const mount=await rpc(mountPort,100005,3,1,opaque(Buffer.from(alias)));
 assert.equal(mount.readUInt32BE(0),0,'MOUNT '+alias);
 return mount.subarray(8,8+mount.readUInt32BE(4));
}

async function checkCreatedEntries(exportPath) {
 const root=await mountExport();
 const where=(parent,name)=>Buffer.concat([opaque(parent),opaque(Buffer.from(name))]);
 for (const send of [rpc,udpRpc]) {
  const call=(proc,args)=>send(nfsPort,100003,3,proc,args);
  const dirName='new-directory', dirArgs=where(root,dirName);
  const timedDir=Buffer.concat([dirArgs,words(0,0,0,0,0,2,1700000000,123456700)]);
  const made=await call(9,timedDir);
  assert.deepStrictEqual(made.subarray(0,12),words(0,1,64),'MKDIR handle');
  const dir=made.subarray(12,76);
  assert.deepStrictEqual(dir,await lookupFile(root,dirName));
  assert.deepStrictEqual(made.subarray(76,84),words(1,2),'MKDIR attributes');
  const attrs=await call(1,opaque(dir));
  assert.equal(attrs.readUInt32BE(0),0);
  assert.equal(made.readBigUInt64BE(132),attrs.readBigUInt64BE(56),'MKDIR fileid');
  assert.deepStrictEqual(attrs.subarray(72,80),words(1700000000,123456700),'MKDIR client mtime');
  const dupDir=await call(9,Buffer.concat([dirArgs,words(0,0,0,0,0,1)]));
  assert.equal(dupDir.readUInt32BE(0),17,'duplicate MKDIR');
  assert.equal(dupDir.length,120);
  assert.deepStrictEqual((await call(1,opaque(dir))).subarray(72,80),attrs.subarray(72,80),'duplicate preserves mtime');

  const sized=where(dir,'sized');
  const guarded=Buffer.concat([sized,words(1,0,0,0,1,0,7,0,0)]); // GUARDED, size 7
  const created=await call(8,guarded);
  assert.equal(created.length,280);
  assert.deepStrictEqual(created.subarray(0,12),words(0,1,64),'CREATE handle');
  assert.equal(created.readBigUInt64BE(100),7n,'CREATE size');
  assert.equal(created.readBigUInt64BE(248),attrs.readBigUInt64BE(56),'CREATE parent fileid');
  const duplicate=await call(8,guarded);
  assert.equal(duplicate.length,120);
  assert.deepStrictEqual(duplicate.subarray(0,8),words(17,1),'GUARDED duplicate and pre-op attributes');
  assert.equal(duplicate.readBigUInt64BE(88),attrs.readBigUInt64BE(56),'duplicate parent fileid');
  assert.equal((await call(12,sized)).readUInt32BE(0),0);

  const source=path.join(exportPath,dirName,'source');
  fs.writeFileSync(source,'original',{flag:'wx'});
  const file=await lookupFile(dir,'source'), dest=where(dir,'dest');
  const linked=await call(15,Buffer.concat([opaque(file),dest]));
  assert.equal(linked.readUInt32BE(0),0,'LINK status');
  const alias=await lookupFile(dir,'dest');
  const original=await call(1,opaque(file)), other=await call(1,opaque(alias));
  assert.equal(original.readUInt32BE(0),0);
  assert.equal(other.readUInt32BE(0),0);
  assert.equal(original.readBigUInt64BE(56),other.readBigUInt64BE(56),'LINK fileid');
  fs.unlinkSync(source);
  assert.equal(fs.readFileSync(path.join(exportPath,dirName,'dest'),'utf8'),'original');
  assert.equal((await call(12,dest)).readUInt32BE(0),0);
  assert.equal((await call(13,dirArgs)).readUInt32BE(0),0);
 }
 console.log('PASS TCP/UDP CREATE and duplicate parent WCC, MKDIR and LINK identities, hard link survives removal');
}

async function checkDirectoryReplacement(exportPath) {
 const root=await mountExport();
 for (const send of [rpc,udpRpc]) {
  const src=fs.mkdtempSync(path.join(exportPath,'dir-src-'));
  const dst=fs.mkdtempSync(path.join(exportPath,'dir-dst-'));
  fs.writeFileSync(path.join(src,'child'),'MOVE',{flag:'wx'});
  const source=await lookupFile(root,path.basename(src));
  const child=await lookupFile(source,'child');
  const target=await lookupFile(root,path.basename(dst));
  const where=p=>Buffer.concat([opaque(root),opaque(Buffer.from(path.basename(p)))]);
  const marker=path.join(dst,'keep');
  fs.writeFileSync(marker,'KEEP',{flag:'wx'});
  const occupied=await send(nfsPort,100003,3,14,Buffer.concat([where(src),where(dst)]));
  const denied=occupied.readUInt32BE(0);
  assert(denied===17 || (exportPath.startsWith('\\\\') && denied===10004),
         'unexpected nonempty directory status '+denied);
  assert.deepStrictEqual(await lookupFile(root,path.basename(src)),source);
  assert.deepStrictEqual(await lookupFile(root,path.basename(dst)),target);
  assert.deepStrictEqual(await lookupFile(source,'child'),child);
  assert.equal(fs.readFileSync(marker,'utf8'),'KEEP');
  assert.equal(fs.readFileSync(path.join(src,'child'),'utf8'),'MOVE');
  fs.unlinkSync(marker);
  console.log('PASS RENAME nonempty directory, preserved both trees, status',denied);
  const reply=await send(nfsPort,100003,3,14,Buffer.concat([where(src),where(dst)]));
  const status=reply.readUInt32BE(0);
  if (exportPath.startsWith('\\\\') && status===10004) {
   // A redirector without FileRenameInfoEx must leave both names intact.
   assert.deepStrictEqual(await lookupFile(root,path.basename(src)),source);
   assert.deepStrictEqual(await lookupFile(root,path.basename(dst)),target);
   assert.deepStrictEqual(fs.readdirSync(dst),[]);
   assert.equal(fs.readFileSync(path.join(src,'child'),'utf8'),'MOVE');
   console.log('PASS UNC RENAME directory: NOTSUPP preserves both directories');
  } else {
   assert.equal(status,0,'RENAME over empty directory');
   assert.equal(fs.existsSync(src),false);
   assert.deepStrictEqual(await lookupFile(root,path.basename(dst)),source);
   assert.deepStrictEqual(await lookupFile(source,'child'),child);
   assert.deepStrictEqual(await send(nfsPort,100003,3,1,opaque(target)),words(70),'replaced handle');
   assert.equal(fs.readFileSync(path.join(dst,'child'),'utf8'),'MOVE');
   console.log('PASS RENAME directory: moved child and retired target handle');
  }
 }
}

async function checkUncLookup(exportPath) {
 if (!exportPath.startsWith('\\\\')) return;
 // Keep the child name fixed. Change only the depth of the mounted parent.
 const lengths=[277,278,279,299];
 const width=Math.min(120,lengths[0]-exportPath.length-3);
 if (width<1) {
  console.log('SKIP UNC boundary: export path already too long',exportPath.length);
  return;
 }
 const name='d'.repeat(width);
 const statuses=[];
 for (const length of lengths) {
  const parent='p'.repeat(length-exportPath.length-width-2);
  const dir=path.join(exportPath,parent);
  const child=path.join(dir,name);
  assert.equal(child.length,length);
  fs.mkdirSync(dir);
  try {
   fs.mkdirSync(child);
   try {
    const root=await mountExport('/test/'+parent);
    const reply=await rpc(nfsPort,100003,3,3,Buffer.concat([opaque(root),opaque(Buffer.from(name))]));
    const status=reply.readUInt32BE(0);
    console.log('UNC LOOKUP length='+length+' status='+status);
    statuses.push(status);
    if (status===0) {
     const handle=reply.subarray(8,8+reply.readUInt32BE(4));
     const attrs=await rpc(nfsPort,100003,3,1,opaque(handle));
     assert.equal(attrs.readUInt32BE(0),0,'GETATTR length='+length);
     assert.equal(attrs.readUInt32BE(4),2,'expected directory');
    }
   } finally { fs.rmdirSync(child); }
  } finally { fs.rmdirSync(dir); }
 }
 assert.deepStrictEqual(statuses,lengths.map(()=>0),'UNC LOOKUP statuses');
}

async function lookupFile(rootHandle,filename) {
 const lookup=await rpc(nfsPort,100003,3,3,Buffer.concat([opaque(rootHandle),opaque(Buffer.from(filename))]));
 assert.equal(lookup.readUInt32BE(0),0,'LOOKUP '+filename);
 return lookup.subarray(8,8+lookup.readUInt32BE(4));
}

function skipAttributes(reply,pos,size) {
 const present=reply.readUInt32BE(pos);
 assert(present<=1,'invalid attribute flag');
 return pos+4+present*size;
}

function checkWccSizes(reply,before,after) {
 assert.equal(reply.readUInt32BE(4),1,'WCC before attributes');
 assert.equal(reply.readBigUInt64BE(8),BigInt(before),'WCC size before');
 assert.equal(reply.readUInt32BE(32),1,'WCC after attributes');
 assert.equal(reply.readBigUInt64BE(56),BigInt(after),'WCC size after');
}

async function writeNfsFileSync(handle,offset,data,send=rpc,sizes,accepted) {
 const FILE_SYNC=2;
 const payload=Buffer.from(data);
 const write=await send(nfsPort,100003,3,7,Buffer.concat([
  opaque(handle),words(Math.floor(offset/2**32),offset,payload.length,FILE_SYNC),opaque(payload)
 ]));
 assert.equal(write.readUInt32BE(0),0,'WRITE status');
 if (sizes) checkWccSizes(write,...sizes);
 const pos=skipAttributes(write,skipAttributes(write,4,24),84); // pre/post WCC
 assert.equal(write.length,pos+16,'WRITE count, commitment and verifier');
 assert.equal(write.readUInt32BE(pos),accepted ?? payload.length,'acknowledged bytes');
 assert.equal(write.readUInt32BE(pos+4),FILE_SYNC,'WRITE commitment');
 return write.subarray(pos+8);
}

async function checkCommit(handle,size,verifier,send=rpc) {
 const commit=await send(nfsPort,100003,3,21,Buffer.concat([opaque(handle),words(0,0,0)]));
 assert.equal(commit.readUInt32BE(0),0,'COMMIT status');
 assert.equal(commit.length,128);
 checkWccSizes(commit,size,size);
 assert.deepStrictEqual(commit.subarray(16,32),commit.subarray(104,120),'COMMIT mtime and ctime');
 assert.deepStrictEqual(commit.subarray(120),verifier,'COMMIT verifier');
}

async function checkFileImage(handle,bytes,send=rpc) {
 const attrs=await send(nfsPort,100003,3,1,opaque(handle));
 assert.equal(attrs.readUInt32BE(0),0,'GETATTR');
 assert.equal(attrs.readBigUInt64BE(24),BigInt(bytes.length),'size');
 await checkRead(handle,send,4096,bytes,true);
}

async function checkRead(handle,send,count,bytes,eof,offset=0) {
 const read=await send(nfsPort,100003,3,6,Buffer.concat([opaque(handle),words(Math.floor(offset/2**32),offset,count)]));
 assert.equal(read.readUInt32BE(0),0,'READ');
 const body=skipAttributes(read,4,84);
 assert.equal(read.readUInt32BE(body),bytes.length,'READ count');
 assert.equal(read.readUInt32BE(body+4),Number(eof),'READ EOF');
 assert.deepStrictEqual(read.subarray(body+8),opaque(bytes),'file contents');
}

async function checkTransferLimit(handle,fixture,send,limit) {
 // A client using the old 64 KiB maximum must still get a reply over UDP.
 const original=Buffer.alloc(65536,0x43);
 fs.writeFileSync(fixture,original);
 await checkRead(handle,send,original.length,original.subarray(0,limit),limit===original.length);
 fs.truncateSync(fixture,0);

 const info=await send(nfsPort,100003,3,19,opaque(handle));
 assert.equal(info.readUInt32BE(0),0,'FSINFO status');
 const pos=skipAttributes(info,4,84);
 assert.equal(info.length,pos+48,'FSINFO result size');
 for (const [field,start] of [['READ',pos],['WRITE',pos+12]]) {
  assert.equal(info.readUInt32BE(start),limit,field+' maximum');
  assert.equal(info.readUInt32BE(start+4),32768,field+' preferred size');
 }

 const bytes=Buffer.alloc(limit,0x41);
 const verifier=await writeNfsFileSync(handle,0,bytes,send,[0,limit]);
 await checkRead(handle,send,limit,bytes,true);
 // Leave a sentinel just outside the accepted prefix of an oversized WRITE.
 const size=limit+1;
 await writeNfsFileSync(handle,limit,'!',send,[limit,size]);
 const oversized=Buffer.alloc(limit+1,0x42);
 const short=await writeNfsFileSync(handle,0,oversized,send,[size,size],limit);
 assert.deepStrictEqual(short,verifier);
 const prefix=oversized.subarray(0,limit);
 const expected=Buffer.concat([prefix,Buffer.from('!')]);
 assert.deepStrictEqual(fs.readFileSync(fixture),expected);
 await checkCommit(handle,size,short,send);
 await checkRead(handle,send,limit+1,prefix,false);
}

async function checkWriteTransports(exportPath) {
 const root=await mountExport();
 for (const [transport,send,limit] of [['UDP',udpRpc,32768],['TCP',rpc,65536]]) {
  const filename='write-'+transport+'.bin';
  const expected=Buffer.from('HEADnewTAIL');
  const fixture=path.join(exportPath,filename);
  fs.writeFileSync(fixture,'HEADoldTAIL',{flag:'wx'});
  const handle=await lookupFile(root,filename);
  const verifier=await writeNfsFileSync(handle,4,'new',send,[expected.length,expected.length]);
  await checkCommit(handle,expected.length,verifier,send);
  await checkFileImage(handle,expected,send);
  console.log('PASS '+transport+' WRITE: middle overwrite, WCC, FILE_SYNC, COMMIT and READ');
  await checkTransferLimit(handle,fixture,send,limit);
  console.log('PASS '+transport+' FSINFO, exact and short READ/WRITE at '+limit+' bytes');
 }
}

async function checkLostWriteReply(exportPath) {
 const filename='retry.bin', expected=Buffer.from('HEADnewTAIL');
 fs.writeFileSync(path.join(exportPath,filename),'HEADold',{flag:'wx'});
 const handle=await lookupFile(await mountExport(),filename);
 const lost=new Error('discarded WRITE reply');
 // Only the transport sees the first reply. Wait for success before dropping
 // it, so a failed first request cannot be hidden by a successful retry.
 const dropReply=rpcOver(async (port,body)=>{
  const reply=await tcpExchange(port,body);
  assert.deepStrictEqual(reply.subarray(0,28),words(body.readUInt32BE(0),1,0,0,0,0,0));
  throw lost;
 });
 const write=send=>writeNfsFileSync(handle,4,'newTAIL',send);
 await assert.rejects(write(dropReply),error=>error===lost);
 await checkFileImage(handle,expected);
 const verifier=await write(rpc); // tcpExchange opens a fresh connection.
 await checkCommit(handle,expected.length,verifier);
 await checkFileImage(handle,expected);
 console.log('PASS TCP WRITE: lost reply, reconnect and retry without a second extension');
}

async function checkOverlappingWrites(exportPath) {
 const filename='overlap.bin', fixture=path.join(exportPath,filename);
 fs.writeFileSync(fixture,'0------7',{flag:'wx'});
 const handle=await lookupFile(await mountExport(),filename);
 // Each rpc() opens a separate TCP connection. Reply order cannot tell us
 // which WRITE ran last, but the overlap must come from one complete WRITE.
 const [first,second]=await Promise.all([
  writeNfsFileSync(handle,1,'ABCD'),writeNfsFileSync(handle,3,'wxyz')
 ]);
 assert.deepStrictEqual(first,second,'WRITE verifiers');
 const actual=fs.readFileSync(fixture);
 assert(actual.equals(Buffer.from('0ABCDyz7')) || actual.equals(Buffer.from('0ABwxyz7')),
        'unexpected bytes after overlapping WRITEs: '+actual.toString('hex'));
 await checkFileImage(handle,actual);
 console.log('PASS overlapping WRITE on two TCP connections');
}

async function checkFileSyncRestart(exportPath,restart) {
 const filename='sync.bin';
 fs.writeFileSync(path.join(exportPath,filename),'HEADoldTAIL',{flag:'wx'});
 let handle=await lookupFile(await mountExport(),filename);
 for (const [scenario,offset,data,expected] of [
  ['overwrite',4,'NEW','HEADNEWTAIL'],
  ['extend',13,'end','HEADNEWTAIL\0\0end']
 ]) {
  await writeNfsFileSync(handle,offset,data);
  // Do not issue COMMIT or inspect the file between acknowledgement and termination.
  await restart();
  const previous=handle;
  handle=await lookupFile(await mountExport(),filename);
  assert(!handle.equals(previous),'restart reused a file handle');
  const stale=await rpc(nfsPort,100003,3,1,opaque(previous));
  assert.equal(stale.readUInt32BE(0),70,'pre-restart handle must be stale');

  await checkFileImage(handle,Buffer.from(expected));
  console.log('PASS FILE_SYNC '+scenario+' after forced server restart');
 }
}

async function nfsRead(fixture,expected,listingName) {
 const filename=path.basename(fixture);
 const port=await rpc(portmapPort,100000,2,3,words(100005,3,6,0));assert.equal(port.readUInt32BE(0),mountPort);
 const rootHandle=await mountExport();
 for(const name of ['..','../outside','..\\outside','C:escape']) {
  await rpc(nfsPort,100003,3,3,Buffer.concat([opaque(rootHandle),opaque(Buffer.from(name))]),4);
 }
 let fileHandle=await lookupFile(rootHandle,filename);
 await checkAccess(rootHandle,fileHandle,fixture);
 await checkNfsReplies(rootHandle,fileHandle);
 const read=await rpc(nfsPort,100003,3,6,Buffer.concat([opaque(fileHandle),words(0,0,4096)]));
 assert.equal(read.readUInt32BE(0),0);let pos=4;const hasAttributes=read.readUInt32BE(pos);pos+=4;if(hasAttributes)pos+=84;
 const count=read.readUInt32BE(pos);const length=read.readUInt32BE(pos+8);assert.equal(count,expected.length);assert.equal(length,expected.length);
 assert.deepEqual(read.subarray(pos+12,pos+12+length),expected);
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
  const staleCommit=await rpc(nfsPort,100003,3,21,Buffer.concat([opaque(fileHandle),words(0,0,0)]));
  assert.deepEqual(staleCommit,words(70,0,0));
  const replacementRead=await rpc(nfsPort,100003,3,6,Buffer.concat([opaque(replacementHandle),words(0,0,4096)]));
  assert.equal(replacementRead.readUInt32BE(0),0);
  fileHandle=replacementHandle;
 } finally { fs.unlinkSync(moved); }
 const invalidOffset=await rpc(nfsPort,100003,3,7,Buffer.concat([opaque(fileHandle),words(0xffffffff,0xffffffff,1,2),opaque(Buffer.from('!'))]));
 assert.equal(invalidOffset.readUInt32BE(0),22);
 let verifier;
 for(const stable of [2,0]) {
  const write=await rpc(nfsPort,100003,3,7,Buffer.concat([opaque(fileHandle),words(0,0,1,stable),opaque(expected.subarray(0,1))]));
  assert.equal(write.readUInt32BE(0),0);
  verifier=write.subarray(-8);
 }
 await checkCommit(fileHandle,expected.length,verifier);
 const setattr=await rpc(nfsPort,100003,3,2,Buffer.concat([opaque(fileHandle),words(0,0,0,1,0,expected.length-1,0,0,0)]));
 assert.equal(setattr.readUInt32BE(0),0);
 assert.deepEqual(fs.readFileSync(fixture),expected.subarray(0,expected.length-1));
 fs.writeFileSync(fixture,expected);
 const largeSetattr=await rpc(nfsPort,100003,3,2,Buffer.concat([opaque(fileHandle),words(0,0,0,1,0xffffffff,0xffffffff,0,0,0)]));
 assert.equal(largeSetattr.readUInt32BE(0),22);
 assert.deepEqual(fs.readFileSync(fixture),expected);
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
 const directory=path.join(path.dirname(fixture),listingName);
 await checkDirectoryPages(dirHandle,fileHandle,directory);
 await longDirectory(dirHandle,directory);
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
async function checkLoopbackPorts() {
 for (const port of [portmapPort,mountPort,nfsPort]) {
  const tcpProbe=net.createServer();
  const listening=once(tcpProbe,'listening');
  tcpProbe.listen({port,host:'127.0.0.1'});
  await listening;
  await new Promise(resolve=>tcpProbe.close(resolve));

  const udpProbe=dgram.createSocket('udp4');
  try {
   const bound=once(udpProbe,'listening');
   udpProbe.bind(port,'127.0.0.1');
   await bound;
  } finally { udpProbe.close(); }
 }
}

async function releaseSmoke(exportPath) {
 const fixture=path.join(exportPath,'release.bin');
 fs.writeFileSync(fixture,'HEADKEEP',{flag:'wx'});
 const file=await lookupFile(await mountExport(),'release.bin');
 const verifier=await writeNfsFileSync(file,0,'TEST',rpc,[8,8]);
 await checkFileImage(file,Buffer.from('TESTKEEP'));
 console.log('PASS release MOUNT LOOKUP WRITE READ');
 // Only extend the file after Windows confirms it is sparse.
 execFileSync('fsutil.exe',['sparse','setflag',fixture],{stdio:'inherit'});
 const boundary=2**32;
 assert.deepStrictEqual(await writeNfsFileSync(file,boundary-2,'ABCD',rpc,[8,boundary+2]),verifier);
 assert.deepStrictEqual(await writeNfsFileSync(file,boundary+4,'EFGH',rpc,[boundary+2,boundary+8]),verifier);
 const attrs=await rpc(nfsPort,100003,3,1,opaque(file));
 assert.equal(attrs.readUInt32BE(0),0,'GETATTR');
 assert.equal(attrs.readBigUInt64BE(24),BigInt(boundary+8));
 await checkRead(file,rpc,8,Buffer.from('TESTKEEP'),false);
 await checkRead(file,rpc,12,Buffer.from('ABCD\0\0EFGH'),true,boundary-2);
 await checkCommit(file,boundary+8,verifier);
 console.log('PASS release sparse WRITE across 4 GiB, sentinel, GETATTR, READ and COMMIT');
}

async function main() {
 const release=process.argv[2]==='--release';
 const smoke=release || process.argv[2]==='--smoke';
 if (release) assert.equal(portOffset,0,'release must use service ports');
 const root=path.resolve(__dirname,'..');
 const filename=`nfs-smoke-${process.pid}.txt`, expected=Buffer.from('NFSv3 read smoke test\n');
 const executable=smoke ? path.resolve(process.argv[3]) : process.env.CODEX_TEST_SERVER_EXE || path.join(root,'build-codex/out/WinNFSd.exe');
 const exportParent=smoke ? fs.realpathSync.native(require('os').tmpdir()) : path.resolve(process.env.CODEX_TEST_EXPORT_PATH || path.join(root,'build-codex'));
 const exportPath=fs.mkdtempSync(path.join(exportParent,'rpc-export-'));
 let child;
 async function startServer() {
  // Windows can allow a loopback bind alongside a wildcard listener.
  // Never send the smoke test to an installed service.
  const bindings=()=>execFileSync('netstat.exe',['-ano'],{encoding:'utf8',windowsHide:true})
   .split(/\r?\n/).map(line=>line.trim().split(/\s+/));
  const ports=[portmapPort,mountPort,nfsPort];
  if (smoke) for (const [proto,address,,state] of bindings()) {
   if (proto!=='UDP' && !(proto==='TCP' && state==='LISTENING')) continue;
   assert(!ports.includes(Number(address.split(':').pop())), 'service port occupied: '+address);
  }
  await checkLoopbackPorts();
  child=spawn(executable,['-addr','127.0.0.1','-id','1000','1001',exportPath,'/test'],{stdio:['pipe','pipe','ignore']});
  if (smoke) child.stdout.pipe(process.stdout,{end:false});
  else child.stdout.resume();
  await once(child,'spawn');
  if (smoke) {
   for (let attempt=0;attempt<30;attempt++) {
    assert(child.exitCode===null && child.signalCode===null,'server exited during startup');
    const listeners=bindings().filter(([proto,,,state,pid])=>
     proto==='TCP' && state==='LISTENING' && Number(pid)===child.pid);
    if (ports.every(port=>listeners.some(row=>row[1]==='127.0.0.1:'+port))) return;
    await delay(100);
   }
   throw Error('test server did not acquire its loopback ports');
  }
  for (const port of [portmapPort,mountPort,nfsPort]) {
   for (let attempt=0;;attempt++) {
    assert(child.exitCode===null && child.signalCode===null,'server exited during startup');
    const socket=net.createConnection(port,'127.0.0.1');
    try {
     await once(socket,'connect');
     break;
    } catch (error) {
     if (error.code!=='ECONNREFUSED' || attempt>=49) throw error;
     await delay(100);
    } finally { socket.destroy(); }
   }
  }
 }
 async function killServer() {
  const exited=once(child,'exit');
  assert(child.kill('SIGKILL'),'failed to terminate test server');
  await exited;
 }
 try {
  if (smoke) {
   await startServer();
   await releaseSmoke(exportPath);
   const exit=once(child,'exit',{signal:AbortSignal.timeout(10000)});
   child.stdin.end('quit\ny\n');
   assert.deepStrictEqual(await exit,[0,null],'clean shutdown');
   return;
  }
  const fixture=path.join(exportPath,filename);
  fs.writeFileSync(fixture,expected,{flag:'wx'});
  const listing=path.join(exportPath,'listing');
  fs.mkdirSync(listing);
  const entries=['rename-me','remove-me','a'.repeat(200),...Array.from({length:140},(_,i)=>`file-${i}`)];
  for (const entry of entries) fs.writeFileSync(path.join(listing,entry),'x',{flag:'wx'});

  await startServer();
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
   await new Promise((resolve,reject)=>{
    s.once('connect',resolve);
    s.once('error',error=>reject(new Error(`portmapper reset burst, connection ${i+1}/30: ${error.message}`,{cause:error})));
   });
   s.write(record.subarray(0,12)); s.resetAndDestroy();
  }
  await delay(300);
  await tcp([record]); // A fresh portmapper NULL call must still receive its reply.
  const cpu=()=>Number(execFileSync('powershell.exe',['-NoProfile','-Command',`(Get-Process -Id ${child.pid}).CPU`],{encoding:'utf8',windowsHide:true}).trim());
  const before=cpu(); await delay(2000); const elapsed=cpu()-before;
  assert(elapsed < 1, `excessive CPU after disconnect: ${elapsed.toFixed(3)}s`);
  await udpRpc(portmapPort,100000,2,0,Buffer.alloc(0));
  await checkVersions();
  await checkPortmap();
  await checkMountRecords(exportPath);
  await checkReset(child,filename,expected);
  await nfsRead(fixture,expected,path.basename(listing));
  await checkCreatedEntries(exportPath);
  await checkDirectoryReplacement(exportPath);
  await checkUncLookup(exportPath);
  await checkWriteTransports(exportPath);
  await checkLostWriteReply(exportPath);
  await checkOverlappingWrites(exportPath);
  await checkFileSyncRestart(exportPath,async()=>{
   await killServer();
   await startServer();
  });
  console.log(`RPC TCP/UDP, MOUNT, NFSv3 LOOKUP/READ/READDIR/READDIRPLUS, long paths, stale directories, invalid handles and reconnects passed; CPU after RST: ${elapsed.toFixed(3)}s over 2s`);
 } finally {
  if (child?.pid && child.exitCode === null && child.signalCode === null) {
   await killServer();
  }
  fs.rmSync(exportPath,{recursive:true,force:true});
 }
}
main().catch(e=>{console.error(e);process.exitCode=1});
