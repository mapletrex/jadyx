// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// The Portal page turns a solid NSZ into a block one while it sends it. The files here are made up:
// random and patterned bytes in the layout of github.com/nicoboss/nsz.
const fs=require('node:fs'),vm=require('node:vm'),zlib=require('node:zlib'),assert=require('node:assert/strict'),{MessageChannel}=require('node:worker_threads');
if(!zlib.zstdCompressSync){console.log('SKIP: this Node has no zstd');process.exit(0);}
const page=fs.readFileSync('src/jadyx/storage/network_portal_page.h','utf8').match(/<script>([\s\S]*?)<\/script>/)[1];
let seed=9;const random=n=>{seed=(Math.imul(seed,1664525)+1013904223)>>>0;return Math.floor(seed/4294967296*n);};
const bytes=n=>{const b=Buffer.alloc(n);for(let i=0;i<n;){const run=Math.min(n-i,1+random(60000)),kind=random(4);
 if(kind===0)for(let k=0;k<run;k++)b[i+k]=random(256);else if(kind===1)b.fill(random(256),i,i+run);
 else if(kind===2)for(let k=0;k<run;k++)b[i+k]=100+random(1+random(40));else for(let k=0;k<run;k++)b[i+k]=i+k>999?b[i+k-1-random(3)*300]:k;i+=run;}return b;};
const u32=n=>{const b=Buffer.alloc(4);b.writeUInt32LE(n);return b;},u64=n=>{const b=Buffer.alloc(8);b.writeBigUInt64LE(BigInt(n));return b;};
function container(files){
 const names=Buffer.concat(files.map(([name])=>Buffer.from(name+'\0'))),entries=[];let at=0,name=0;
 for(const [title,data] of files){entries.push(u64(at),u64(data.length),u32(name),u32(0));at+=data.length;name+=title.length+1;}
 return Buffer.concat([Buffer.from('PFS0'),u32(files.length),u32(names.length),u32(0),...entries,names,...files.map(([,data])=>data)]);
}
function ncz(size,cuts,level,block){
 const top=bytes(0x4000),body=bytes(size),points=[0x4000,...cuts.map(cut=>0x4000+cut),0x4000+size],sections=[];
 for(let i=0;i+1<points.length;i++)sections.push(u64(points[i]),u64(points[i+1]-points[i]),u64(i%2?1:3),u64(0),bytes(32));
 const start=Buffer.concat([top,Buffer.from('NCZSECTN'),u64(points.length-1),...sections]);
 const count=Math.ceil(size/131072),sizes=Buffer.concat(Array.from({length:count},(_,i)=>u32(Math.min(131072,size-i*131072))));
 const blocks=Buffer.concat([start,Buffer.from('NCZBLOCK'),Buffer.from([2,1,0,17]),u32(count),u64(size),sizes,body]);
 return [block?blocks:Buffer.concat([start,zlib.zstdCompressSync(body,{params:{[zlib.constants.ZSTD_c_compressionLevel]:level}})]),blocks];
}
function sample(parts,extra=true){
 const solid=[],block=[];parts.forEach((part,i)=>{const [a,b]=ncz(...part),name=String(i).repeat(32)+'.ncz';solid.push([name,a]);block.push([name,b]);});
 if(extra)for(const list of [solid,block])list.push(['f'.repeat(32)+'.cnmt.nca',Buffer.alloc(3000,7)],['f'.repeat(32)+'.tik',Buffer.alloc(704,1)],['empty.cert',Buffer.alloc(0)]);
 return [container(solid),container(block)];
}
const file=(data,name='Game.nsz')=>({name,size:data.length,lastModified:5,slice:(a,b=data.length)=>({size:Math.min(b,data.length)-a,arrayBuffer:async()=>{const part=data.subarray(a,b);return part.buffer.slice(part.byteOffset,part.byteOffset+part.length);}})});
const code=page.match(/const solidNsz=\(\(\)=>\{[\s\S]*?\n\}\)\(\);/)[0];
const solidNsz=vm.runInNewContext(code+'\nsolidNsz',{Uint8Array,Uint32Array,Uint16Array,Int32Array,DataView,ArrayBuffer,Math,Promise,Error,MessageChannel,setTimeout});
const whole=async(source,piece)=>{const layout=await solidNsz.open(source);assert.ok(layout.solid);
 const out=solidNsz.pieces(source,layout,()=>{},piece),parts=[];
 for(let at=0;at<out.size;){const got=Buffer.from(await out.slice(at).arrayBuffer());parts.push(got);at+=got.length;}return [out,Buffer.concat(parts)];};
(async()=>{
 const samples=[sample([[3_000_000,[500_000,1_234_567],18],[70_001,[0x4010],3]]),sample([[131072,[],19]],false),sample([[131073,[16],1],[1,[],1],[900_000,[],9]])];
 for(const [solid,block] of samples)for(const piece of [65_536,1_000_003,32<<20]){
  const [out,all]=await whole(file(solid),piece);
  assert.equal(out.size,block.length);assert.ok(all.equals(block),'the block NSZ');assert.equal(out.name,'Game.nsz');
  // A block cut off by the network, an older one, and a page opened again in the middle.
  for(let i=0;i<12;i++){const at=random(out.size),got=Buffer.from(await out.slice(at).arrayBuffer());assert.ok(got.length>0&&got.equals(block.subarray(at,at+got.length)));}
 }
 console.log('PASS: solid NSZ sent as block NSZ, any piece size, resent and resumed pieces');
 const [solid,block]=samples[0];
 assert.equal((await solidNsz.open(file(block))).solid,false);
 await assert.rejects(solidNsz.open(file(Buffer.from('not a container, but long enough'))));
 await assert.rejects(solidNsz.open(file(solid.subarray(0,solid.length-900))));
 let refused=0;for(let i=0;i<40;i++){const bad=Buffer.from(solid);bad.fill(random(256),30_000+random(400_000),30_000+random(400_000)+400);
  try{const [,all]=await whole(file(bad),1<<20);assert.equal(all.length,block.length);}catch(error){assert.equal(error.message,'damaged');refused++;}}
 assert.ok(refused>10,'damage is noticed');
 let fail=false;const flaky={...file(solid),slice:(a,b)=>{if(a>200_000&&fail){fail=false;return {arrayBuffer:async()=>new ArrayBuffer(1)};}return file(solid).slice(a,b);}};
 const layout=await solidNsz.open(flaky);fail=true;const out=solidNsz.pieces(flaky,layout,()=>{},32<<20);
 await assert.rejects(out.slice(0).arrayBuffer(),{message:'interrupted'});assert.ok(Buffer.from(await out.slice(0).arrayBuffer()).equals(block));
 console.log('PASS: block NSZ left alone, damaged files stopped, a failed read is tried again');
 await browser(solid,block);await browser(block,block);await browser(solid,block,{drop:true});
 console.log('PASS: the page sends them (mock HTTP), with a lost connection too');
 process.exit(0);
})().catch(error=>{console.error(error);process.exit(1);});

// The whole page with a file picked, against a console that keeps what it is sent.
async function browser(data,expected,{drop=false}={}){
 const elements=new Map(),callbacks=new Map(),stored=[];
 const node=()=>({classList:{toggle(){},add(){},remove(){},contains:()=>false},style:{setProperty(){}},dataset:{},append(){},replaceChildren(){},setAttribute(){},removeAttribute(){},querySelector:()=>node(),querySelectorAll:()=>[],closest:()=>null,focus(){},parentElement:{classList:{add(){},remove(){}}}});
 const element=id=>{if(!elements.has(id))elements.set(id,{...node(),value:'',textContent:'',files:[],hidden:false,disabled:false,addEventListener:(event,callback)=>callbacks.set(id+':'+event,callback)});return elements.get(id);};
 let job={id:'',phase:'idle',offset:0,received:0,length:0,free_bytes:2**40,available:true,busy:false,error:''},dropped=!drop;
 const response=(status,json={},headers={})=>({status,ok:status<300,json:async()=>JSON.parse(JSON.stringify(json)),headers:{get:key=>headers[key]??null}});
 const fetch=async(url,request={})=>{
  if(url.endsWith('/pair'))return response(200,{session:'s'});if(url.endsWith('/status'))return response(200,{uploads:true,transfer:job});
  if(url==='/api/v1/uploads'){const meta=Object.fromEntries(request.headers['Upload-Metadata'].split(',').map(x=>x.split(' ')).map(([k,v])=>[k,Buffer.from(v,'base64').toString()]));
   job={...job,id:'a'.repeat(32),name:meta.filename,fingerprint:meta.fingerprint,length:Number(request.headers['Upload-Length']),phase:'receiving'};return response(201,{},{Location:'/api/v1/uploads/'+job.id});}
  if(request.method==='HEAD')return response(200,{},{'Upload-Offset':String(job.offset)});
  if(url.endsWith('/finish')){job.phase='complete';return response(204);}return response(204);};
 class XHR{constructor(){this.headers={};this.upload={};}open(){}setRequestHeader(k,v){this.headers[k]=v;}abort(){this.onabort();}getResponseHeader(){return String(job.offset);}
  send(blob){blob.arrayBuffer().then(sent=>{assert.equal(Number(this.headers['Upload-Offset']),job.offset);let part=Buffer.from(sent);
   if(!dropped){dropped=true;part=part.subarray(0,100_003);stored.push(part);job.offset+=part.length;this.onerror();return;}
   stored.push(part);job.offset+=part.length;this.status=204;this.onload();});}}
 const context=vm.createContext({Blob,document:{getElementById:element,documentElement:{},createElement:node,querySelectorAll:()=>[],body:{classList:{toggle(){},add(){},remove(){}},append(){}}},navigator:{language:'en'},location:{search:'',hash:''},
  URLSearchParams,TextEncoder,Uint8Array,Uint32Array,DataView,ArrayBuffer,MessageChannel,performance,XMLHttpRequest:XHR,fetch,btoa:v=>Buffer.from(v,'binary').toString('base64'),setTimeout:(f,ms)=>setTimeout(f,Math.min(ms||0,5)),clearTimeout,setInterval:()=>1,clearInterval(){}});
 vm.runInContext(page,context);
 element('code').value='1234';await callbacks.get('pair:submit')({preventDefault(){}});
 element('files').files=[file(data)];callbacks.get('files:change')();await callbacks.get('send:click')();
 assert.equal(element('message').textContent,'Installed in your library');assert.equal(job.name,'Game.nsz');assert.equal(job.length,expected.length);
 assert.ok(Buffer.concat(stored).equals(expected),'the console got the block NSZ');
}
