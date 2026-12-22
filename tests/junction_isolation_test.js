const portOffset = Number(process.env.WINNFSD_TEST_PORT_OFFSET || 0);
const portmapPort = 111 + portOffset, mountPort = 1058 + portOffset, nfsPort = 2049 + portOffset;
const fs = require('fs');
const net = require('net');
const path = require('path');
const assert = require('assert');
const { spawn } = require('child_process');

const root = path.resolve(__dirname, '..', 'build-codex');
const prefix = `junction-test-${process.pid}`;
const exported = path.join(root, prefix + '-export');
const outside = path.join(root, prefix + '-outside');
const inside = path.join(exported, 'inside');
const link = path.join(exported, 'link');
const exe = process.env.CODEX_TEST_SERVER_EXE || path.join(root, 'next', 'out', 'WinNFSd.exe');
const delay = ms => new Promise(resolve => setTimeout(resolve, ms));
const words = (...values) => {const b=Buffer.alloc(values.length*4);values.forEach((v,i)=>b.writeUInt32BE(v>>>0,i*4));return b};
const opaque = data => Buffer.concat([words(data.length),data,Buffer.alloc((4-data.length%4)%4)]);
const record = body => {const h=words((0x80000000+body.length)>>>0);return Buffer.concat([h,body])};

async function rpc(port, program, version, procedure, args) {
    const body=Buffer.concat([words(0x12345678,0,2,program,version,procedure,0,0,0,0),args]);
    const socket=net.createConnection(port,'127.0.0.1');
    const result=new Promise((resolve,reject)=>{
        let data=Buffer.alloc(0);
        socket.setTimeout(3000,()=>reject(Error('RPC timeout')));
        socket.on('error',reject);socket.on('end',()=>reject(Error('RPC closed')));
        socket.on('data',chunk=>{data=Buffer.concat([data,chunk]);if(data.length>=4 && data.length>=4+(data.readUInt32BE(0)&0x7fffffff))resolve(data.subarray(4))});
    });
    await new Promise((resolve,reject)=>{socket.once('connect',resolve);socket.once('error',reject)});
    socket.write(record(body));const reply=await result;socket.destroy();
    assert.equal(reply.readUInt32BE(0),0x12345678);
    return {accept:reply.readUInt32BE(20),body:reply.subarray(24)};
}
async function lookup(handle,name) {
    const result=await rpc(nfsPort,100003,3,3,Buffer.concat([opaque(handle),opaque(Buffer.from(name))]));
    if(result.accept!==0 || result.body.readUInt32BE(0)!==0) return null;
    return result.body.subarray(8,8+result.body.readUInt32BE(4));
}
async function read(handle) {
    const result=await rpc(nfsPort,100003,3,6,Buffer.concat([opaque(handle),words(0,0,4096)]));
    if(result.accept!==0 || result.body.readUInt32BE(0)!==0) return null;
    let pos=4;if(result.body.readUInt32BE(pos))pos+=88;else pos+=4;
    const length=result.body.readUInt32BE(pos+8);return result.body.subarray(pos+12,pos+12+length).toString();
}
function removeLink() {
    const info=fs.lstatSync(link,{throwIfNoEntry:false});
    if (!info) return;
    if (!info.isSymbolicLink()) throw Error('refusing to remove non-junction');
    fs.unlinkSync(link);
}
async function checkLink(rootHandle,dir) {
    assert.deepStrictEqual(await lookup(rootHandle,'link'),dir,'target changed link handle');
    const {accept,body}=await rpc(nfsPort,100003,3,5,opaque(dir));
    assert.equal(accept,0);
    assert.equal(body.readUInt32BE(0),0,'READLINK failed');
    assert.equal(body.readUInt32BE(4),1);
    assert.equal(body.readUInt32BE(8),5,'expected NF3LNK');
    const target=body.subarray(96,96+body.readUInt32BE(92)).toString();
    assert.equal(path.resolve(exported,target),inside,'READLINK must be relative to the parent');
}
async function checkTargetReplacement(rootHandle,dir) {
    const moved=inside+'-saved';
    fs.renameSync(inside,moved);
    try {
        await checkLink(rootHandle,dir);
        fs.mkdirSync(inside);
        try {
            await checkLink(rootHandle,dir);
            const stamp=new Date('2001-01-01T00:00:00Z');
            fs.utimesSync(inside,stamp,stamp);
            const times=words(0,0,0,0,0,1,0); // SETATTR mtime to server time
            const result=await rpc(nfsPort,100003,3,2,Buffer.concat([opaque(dir),times]));
            assert.equal(result.accept,0);
            assert.equal(result.body.readUInt32BE(0),0);
            assert.equal(fs.statSync(inside).mtimeMs,stamp.getTime(),'SETATTR changed the target');
        } finally { fs.rmdirSync(inside); }
    } finally { fs.renameSync(moved,inside); }
    await checkLink(rootHandle,dir);
}
async function main() {
    const busy=await new Promise(resolve=>{const s=net.createConnection(portmapPort,'127.0.0.1');s.once('connect',()=>{s.destroy();resolve(true)});s.once('error',()=>resolve(false))});
    if(busy)throw Error(`TCP port ${portmapPort} is already in use`);
    fs.mkdirSync(exported);fs.mkdirSync(outside);fs.mkdirSync(inside);
    fs.writeFileSync(path.join(inside,'marker.txt'),'inside',{flag:'wx'});
    fs.writeFileSync(path.join(outside,'marker.txt'),'outside',{flag:'wx'});
    fs.symlinkSync(inside,link,'junction');
    const child=spawn(exe,['-addr','127.0.0.1',exported,'/test'],{stdio:['pipe','ignore','ignore']});
    try {
        let ready=false;for(let i=0;i<50;i++){if(child.exitCode!==null)throw Error(`server exited ${child.exitCode}`);try{const s=net.createConnection(portmapPort,'127.0.0.1');await new Promise((r,j)=>{s.once('connect',r);s.once('error',j)});s.destroy();ready=true;break}catch(e){await delay(100)}}
        assert(ready,'server not listening');
        const mount=await rpc(mountPort,100005,3,1,opaque(Buffer.from('/test')));
        assert.equal(mount.accept,0);assert.equal(mount.body.readUInt32BE(0),0);
        const rootHandle=mount.body.subarray(8,8+mount.body.readUInt32BE(4));
        const dir=await lookup(rootHandle,'link');assert(dir,'internal junction lookup failed');
        await checkTargetReplacement(rootHandle,dir);
        const file=await lookup(dir,'marker.txt');assert(file,'internal junction child lookup failed');
        assert.equal(await read(file),'inside');
        removeLink();fs.symlinkSync(outside,link,'junction');
        const escaped=await lookup(dir,'marker.txt');
        assert(!escaped,'junction retarget allowed lookup outside the export');
        assert.equal(await read(file),null,'existing file handle escaped after junction retarget');
        console.log('junction identity, dangling READLINK, SETATTR and external junction isolation passed');
    } finally {
        child.kill();removeLink();
        fs.unlinkSync(path.join(inside,'marker.txt'));fs.unlinkSync(path.join(outside,'marker.txt'));
        fs.rmdirSync(inside);fs.rmdirSync(exported);fs.rmdirSync(outside);
    }
}
main().catch(error=>{console.error(error);process.exitCode=1});
