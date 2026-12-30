const portOffset = Number(process.env.WINNFSD_TEST_PORT_OFFSET || 0);
const portmapPort = 111 + portOffset, mountPort = 1058 + portOffset, nfsPort = 2049 + portOffset;
const fs = require('fs');
const net = require('net');
const path = require('path');
const assert = require('assert');
const { spawn, execFileSync } = require('child_process');

const root = path.resolve(__dirname, '..', 'build-codex');
const prefix = `junction-test-${process.pid}`;
// Run with a server built with tests/cp932.manifest for the CP932 cases.
const cp932 = process.env.WINNFSD_TEST_CP932 === '1';
const table = Buffer.from([0x95, 0x5c]); // U+8868
const exportBase = path.join(root, prefix + '-export');
const exported = exportBase + (cp932 ? '\u8868' : '');
const pathFile = path.join(root, prefix + '-paths.txt');
const outside = path.join(root, prefix + '-outside');
const inside = path.join(exported, cp932 ? '\u8868' : 'inside');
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
async function checkLink(rootHandle,dir,name='link') {
    assert.deepStrictEqual(await lookup(rootHandle,name),dir,'target changed link handle');
    const {accept,body}=await rpc(nfsPort,100003,3,5,opaque(dir));
    assert.equal(accept,0);
    assert.equal(body.readUInt32BE(0),0,'READLINK failed');
    assert.equal(body.readUInt32BE(4),1);
    assert.equal(body.readUInt32BE(8),5,'expected NF3LNK');
    const target=body.subarray(96,96+body.readUInt32BE(92));
    assert.equal(target.length,body.readUInt32BE(92));
    if (cp932) {
        assert.deepStrictEqual(target.subarray(0,2).equals(Buffer.from('./')) ? target.subarray(2) : target,
            table, 'READLINK corrupted CP932 target');
    } else assert.equal(path.resolve(exported,target.toString()),inside,'READLINK must be relative to the parent');
}
async function checkShortParent(rootHandle) {
    // Keep the CP932 leaf literal, abbreviate only its ancestor on disk.
    const shortRoot = execFileSync('cmd.exe', ['/d','/u','/c','for %I in (build-codex) do @echo %~sI'],
        {cwd:path.dirname(root), windowsVerbatimArguments:true, encoding:'utf16le'}).trim();
    assert.equal(fs.realpathSync.native(shortRoot),fs.realpathSync.native(root));
    if (shortRoot.toLowerCase() === fs.realpathSync.native(root).toLowerCase()) {
        console.log('SKIP 8.3 READLINK: no short directory alias on this volume');
        return;
    }
    const aliasLink = path.join(exported,'link83');
    const moved = inside+'-saved';
    fs.symlinkSync(path.join(shortRoot,path.basename(exported),path.basename(inside)),aliasLink,'junction');
    try {
        const handle = await lookup(rootHandle,'link83');
        assert(handle,'8.3 junction lookup failed');
        await checkLink(rootHandle,handle,'link83');
        fs.renameSync(inside,moved);
        try {
            await checkLink(rootHandle,handle,'link83');
        } finally { fs.renameSync(moved,inside); }
        console.log('CP932 READLINK with an 8.3 parent and present or missing target passed');
    } finally { fs.unlinkSync(aliasLink); }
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
            const truncate=words(0,0,0,1,0,0,0,0,0);
            const invalid=await rpc(nfsPort,100003,3,2,Buffer.concat([opaque(dir),truncate]));
            assert.equal(invalid.accept,0);
            assert.equal(invalid.body.readUInt32BE(0),22,'SETATTR size on the original link must return INVAL');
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
    const args=['-addr','127.0.0.1'];
    if (cp932) {
        assert(/^[\x00-\x7f]+$/.test(exportBase),'CP932 fixture requires an ASCII build directory');
        fs.writeFileSync(pathFile,Buffer.concat([Buffer.from(exportBase),table,Buffer.from('>/from-'),table,
            Buffer.from('\r\n')]),{flag:'wx'});
        args.push('-pathFile',pathFile);
    }
    const child=spawn(exe,[...args,exported,'/test'],{stdio:['pipe','ignore','ignore']});
    try {
        let ready=false;for(let i=0;i<50;i++){if(child.exitCode!==null)throw Error(`server exited ${child.exitCode}`);try{const s=net.createConnection(portmapPort,'127.0.0.1');await new Promise((r,j)=>{s.once('connect',r);s.once('error',j)});s.destroy();ready=true;break}catch(e){await delay(100)}}
        assert(ready,'server not listening');
        const mount=await rpc(mountPort,100005,3,1,opaque(Buffer.from('/test')));
        assert.equal(mount.accept,0);assert.equal(mount.body.readUInt32BE(0),0);
        const rootHandle=mount.body.subarray(8,8+mount.body.readUInt32BE(4));
        if (cp932) {
            const alias=await rpc(mountPort,100005,3,1,opaque(Buffer.concat([Buffer.from('/from-'),table])));
            assert.equal(alias.accept,0);
            assert.equal(alias.body.readUInt32BE(0),0,'CP932 export from path file failed');
            assert.deepStrictEqual(alias.body.subarray(8,8+alias.body.readUInt32BE(4)),rootHandle);
            const nested=await rpc(mountPort,100005,3,1,opaque(Buffer.concat([Buffer.from('/test/'),table])));
            assert.equal(nested.accept,0);
            assert.equal(nested.body.readUInt32BE(0),0,'CP932 subdirectory mount failed');
            const sub=nested.body.subarray(8,8+nested.body.readUInt32BE(4));
            assert.equal(await read(await lookup(sub,'marker.txt')),'inside');
            console.log('CP932 MOUNT via argument, path file, alias and subdirectory passed');
            await checkShortParent(rootHandle);
        }
        // REMOVE must unlink a directory junction without touching its target.
        const unlink=await rpc(nfsPort,100003,3,12,Buffer.concat([opaque(rootHandle),opaque(Buffer.from('link'))]));
        assert.equal(unlink.accept,0);
        assert.equal(unlink.body.readUInt32BE(0),0,'REMOVE junction');
        assert.equal(fs.lstatSync(link,{throwIfNoEntry:false}),undefined);
        assert.equal(fs.readFileSync(path.join(inside,'marker.txt'),'utf8'),'inside');
        console.log('PASS REMOVE junction preserves target');
        fs.symlinkSync(inside,link,'junction');
        const dir=await lookup(rootHandle,'link');assert(dir,'internal junction lookup failed');
        await checkTargetReplacement(rootHandle,dir);
        const name=cp932 ? table : Buffer.from('timed-dir');
        const where=Buffer.concat([opaque(dir),opaque(name)]);
        const made=await rpc(nfsPort,100003,3,9,Buffer.concat([where,words(0,0,0,0,0,2,1700000000,0)]));
        assert.equal(made.accept,0);
        assert.equal(made.body.readUInt32BE(0),0,'timed MKDIR through internal junction');
        const createdPath=path.join(inside,cp932 ? '\u8868' : 'timed-dir');
        try {
            assert.equal(fs.statSync(createdPath).mtimeMs,1700000000000);
            assert.deepStrictEqual(await lookup(dir,name),made.body.subarray(12,76));
        } finally {
            fs.rmdirSync(createdPath);
        }
        const file=await lookup(dir,'marker.txt');assert(file,'internal junction child lookup failed');
        assert.equal(await read(file),'inside');
        removeLink();fs.symlinkSync(outside,link,'junction');
        const escaped=await lookup(dir,'marker.txt');
        assert(!escaped,'junction retarget allowed lookup outside the export');
        assert.equal(await read(file),null,'existing file handle escaped after junction retarget');
        console.log('junction identity, dangling READLINK, SETATTR and external junction isolation passed');
    } finally {
        child.kill();removeLink();
        if (cp932) fs.unlinkSync(pathFile);
        fs.unlinkSync(path.join(inside,'marker.txt'));fs.unlinkSync(path.join(outside,'marker.txt'));
        fs.rmdirSync(inside);fs.rmdirSync(exported);fs.rmdirSync(outside);
    }
}
main().catch(error=>{console.error(error);process.exitCode=1});
