import assert from 'node:assert/strict';
import {spawnSync} from 'node:child_process';
import {resolve} from 'node:path';
import {pathToFileURL} from 'node:url';

const [native, modules]=process.argv.slice(2);
const {validateToolArguments}=await import(pathToFileURL(resolve(modules,'utils/validation.ts')));
const tool={
 name:'echo',
 parameters:{
  type:'object',
  properties:{
   path:{type:'string'},
   offset:{type:'integer'},
   limit:{type:'integer'},
   flags:{type:'array',items:{type:'boolean'}},
  },
  required:['path','offset'],
  additionalProperties:false,
 },
};

function runNative(args) {
 return spawnSync(native,['--normalize',JSON.stringify(tool.parameters),JSON.stringify(args)],{encoding:'utf8'});
}
function validate(args) {
 return validateToolArguments(tool,{type:'toolCall',id:'fixture',name:tool.name,arguments:args});
}

for(const args of [
 {path:'file.txt',offset:'2',limit:null,flags:['true',0]},
 {path:42,offset:true,flags:[false]},
]) {
 const input=JSON.stringify(args);
 const expected=validate(args);
 const result=runNative(args);
 assert.equal(result.status,0,result.stdout || result.stderr);
 assert.deepEqual(JSON.parse(result.stdout),expected);
 assert.equal(JSON.stringify(args),input);
}

for(const [args,path] of [
 [{path:'file.txt'},'offset'],
 [{path:'file.txt',offset:2,flags:['invalid']},'flags.0'],
]) {
 const checkDiagnostic=message=>{
  assert.ok(message.startsWith('Validation failed for tool "echo":'),message);
  assert.ok(message.includes('  - '+path+': '),message);
  assert.ok(message.trimEnd().endsWith('Received arguments:\n'+JSON.stringify(args,null,2)),message);
 };
 assert.throws(()=>validate(args),error=>{
  checkDiagnostic(error.message);
  return true;
 });
 const result=runNative(args);
 assert.equal(result.status,2,result.stderr);
 checkDiagnostic(result.stdout);
}
