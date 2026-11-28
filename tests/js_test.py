#!/usr/bin/env python3
import pathlib,subprocess,tempfile,unittest,sys
import json
FORGE=pathlib.Path(sys.argv.pop(1)).resolve()
class JavaScriptTest(unittest.TestCase):
 def compile_run(self,source,modules=None,bridge=''):
  with tempfile.TemporaryDirectory() as d:
   p=pathlib.Path(d);(p/'main.fg').write_text(source)
   for name,text in (modules or {}).items():(p/(name+'.fg')).write_text(text)
   r=subprocess.run([str(FORGE),str(p/'main.fg'),'--emit-js','-o',str(p/'main.js'),'-I',str(p)],capture_output=True,text=True)
   self.assertEqual(r.returncode,0,r.stderr)
   (p/'run.cjs').write_text(bridge+'\n'+(p/'main.js').read_text())
   return subprocess.run(['node',str(p/'run.cjs')],capture_output=True,text=True)
 def test_int64_loops_modules_ffi(self):
  r=self.compile_run('import helper; native main { let n: int=0; for(let i: int=0;i<5;i=i+1){n=n+i*i;} println(n);println(9007199254740993);println(helper.read());return 0; }',{'helper':'extern fn js_read(): string; fn read(): string {return js_read();}'},'globalThis.ForgeNative={js_read:()=>"연결 성공"};')
  self.assertEqual(r.returncode,0,r.stderr);self.assertEqual(r.stdout.splitlines(),['30','9007199254740993','연결 성공'])
 def test_callbacks_and_forward_calls(self):
  r=self.compile_run('import helper;native main { helper.start(helper.callback);return 0; }',{'helper':'extern fn js_start(callback: int): int;fn start(callback: int): int{return js_start(callback);}fn callback(value: int): int{println(value);return value;} '},'globalThis.ForgeNative={js_start:fn=>fn(7n)};')
  self.assertEqual(r.returncode,0,r.stderr);self.assertEqual(r.stdout.strip(),'7')
 def test_mixed_float_and_strings(self):
  r=self.compile_run('import strings; native main {println(1.5+2);println(str_len("한글"));println(str_char_at("한글",0));println(str_char_at("a",9));println(str_sub("한글",3,3));return 0;}')
  self.assertEqual(r.returncode,0,r.stderr);self.assertEqual(r.stdout.splitlines(),['3.5','6','237','-1','글'])
 def test_substring_long_scratch_boundaries(self):
  # An astral scalar can straddle the last byte of an eligible request.
  groups = [
   (196604, '😀Z', [(196604, 1), (196604, 2), (196604, 3), (196604, 4),
                    (196605, 3), (196608, 9)]),
   (196599, '\ufeffZ\0é', [(196599, 4), (196598, 7), (196603, 3)]),
   (262144, '😀', [(262144, 4), (262144, 3), (262145, 3), (262148, 99)]),
   # Reuse a grown buffer with fewer written bytes than the requested end.
   (67, 'é', [(67, 200), (69, 200), (68, 200)]),
  ]
  expected = []
  for repeat, tail, ranges in groups:
   data = ('a' * repeat + tail).encode('utf-8')
   for start, length in ranges:
    try:
     expected.append(data[start:start+length].decode('utf-8-sig'))
    except UnicodeDecodeError:
     expected.append({'error': 'TypeError'})
  source = '''import strings;
extern fn check(callback:int):int;
fn sub(s:string, a:int, n:int):string { return str_sub(s,a,n); }
native main { check(sub); return 0; }'''
  bridge = 'const groups='+json.dumps(groups)+';\n'+'''globalThis.ForgeNative={check(sub) {
   for (const [repeat, tail, ranges] of groups) {
    const value='a'.repeat(repeat)+tail;
    for (const [a,n] of ranges) {
     let result;
     try { result=sub(value,BigInt(a),BigInt(n)); }
     catch (error) { result={error:error.name}; }
     console.log(JSON.stringify(result));
    }
   }
   return 0n;
  }};'''
  for setup in ('', 'TextEncoder.prototype.encodeInto = undefined;'):
   with self.subTest(setup=setup):
    result = self.compile_run(source, bridge=setup+bridge)
    self.assertEqual(result.returncode, 0, result.stderr)
    self.assertEqual([json.loads(line) for line in result.stdout.splitlines()], expected)
 def test_substring_utf8_ranges(self):
  values = ['', 'ab\0~\x7f', 'X'*64, 'Y'*65, 'A\0é한😀', 'x\ufeff\ufeffZ', '\ud800X\udfff',
            'a'*63+'한😀', '한'*64, '한'*65, '한'*65+'tail', 'x'*189+'😀Z', 'é']
  groups = []
  expected = []
  for value in values:
   data = value.encode('utf-16', 'surrogatepass').decode('utf-16', 'replace').encode('utf-8')
   offsets = set(range(-1, len(data)+2))
   if len(data) > 32:
    offsets = {-1, 0, 1, 2, 3, 4, 15, 16, 17, 31, 32, 33, 62, 63, 64, 65,
               *range(len(data)-9, len(data)+2)}
   if len(data) >= 188:
    offsets.update(range(188, 194))
   offsets.update((1 << 200, 1 << 1100))
   bounds = sorted(offsets)
   groups.append([value, list(map(str, bounds))])
   for start in bounds:
    for size in bounds:
     if start < 0 or size < 0:
      expected.append(None)
      continue
     try:
      expected.append(data[start:start+size].decode('utf-8-sig'))
     except UnicodeDecodeError:
      expected.append({'error': 'TypeError'})
  source = '''import strings;
extern fn check_ranges(callback:int):int;
fn sub(s:string, start:int, size:int):string { return str_sub(s,start,size); }
native main { check_ranges(sub); return 0; }
'''
  bridge = 'const groups='+json.dumps(groups)+';\n'+'''globalThis.ForgeNative={
   check_ranges(sub) {
    for (const [value, bounds] of groups) {
     for (const start of bounds) for (const size of bounds) {
      let result;
      try { result=sub(value, BigInt(start), BigInt(size)); }
      catch (error) { result={error:error.name}; }
      console.log(JSON.stringify(result));
     }
    }
    return 0n;
   }
  };'''
  for setup in ('', 'TextEncoder.prototype.encodeInto = undefined;'):
   with self.subTest(setup=setup):
    result = self.compile_run(source, bridge=setup+bridge)
    self.assertEqual(result.returncode, 0, result.stderr)
    self.assertEqual([json.loads(line) for line in result.stdout.splitlines()], expected)
 def test_substring_ffi_coercion(self):
  source = '''import strings;
extern fn check_coercions(callback:int):int;
fn sub(s:string, start:int, size:int):string { return str_sub(s,start,size); }
native main { check_coercions(sub); return 0; }
'''
  bridge = '''globalThis.ForgeNative={check_coercions(sub) {
   const log=[];
   function observe(name, value, effect) {
    return {[Symbol.toPrimitive](hint) {
     log.push(name+'/'+hint);
     if (effect) effect(hint);
     return value;
    }};
   }
   function run(...args) {
    let value;
    try { value=sub(...args); } catch (error) { value={error:error.name}; }
    console.log(JSON.stringify([value, log.splice(0)]));
   }
   const s=observe('s','abcde');
   const a=observe('a',1n, hint=>{
    if (hint==='default') log.push(sub('X한Y',1n,3n));
   });
   const n=observe('n',2n);
   run(s,a,n);
   run(s,-1n,n);
   run(s,a,-1n);
   run(observe('s','',()=>{throw new RangeError();}),a,n);
   run(s,observe('a',1n,()=>{throw new SyntaxError();}),n);
   run(s,a,observe('n',2n,hint=>{if (hint==='default') throw new URIError();}));
   run(new String('abcde'),1.5,1.5);
   run('abcde',1n,2);
   run('abcde',new String('1'),new String('2'));
   run('abcde',NaN,2);
   run('abcde',0,Infinity);
   return 0n;
  }};'''
  result = self.compile_run(source, bridge=bridge)
  self.assertEqual(result.returncode, 0, result.stderr)
  prefix = ['a/number','n/number','s/string','a/number','a/default','한','n/default']
  expected = [
   ['bc',prefix], [None,[]], [None,['a/number']],
   [{'error':'RangeError'},prefix[:3]], [{'error':'SyntaxError'},prefix[:1]],
   [{'error':'URIError'},prefix], ['bc',[]], [{'error':'TypeError'},[]],
   ['bcde',[]], ['',[]], ['abcde',[]],
  ]
  self.assertEqual([json.loads(line) for line in result.stdout.splitlines()], expected)
 def test_parameter_shadowing_module_function(self):
  r=self.compile_run('import helper;native main{println(helper.text("value"));return 0;}',{'helper':'fn text(text: string): string {let read: string=text;return read;}fn read(): string{return "wrong";}'})
  self.assertEqual(r.returncode,0,r.stderr);self.assertEqual(r.stdout.strip(),"value")
 def test_utf8_byte_indices(self):
  values = ['', 'A\0é한😀', '\ud800Z\udfff', 'x'*63, '한'*64, '한'*65,
            '한'*63+'ab😀!', 'x'*191+'😀!']
  source = '''import strings;
extern fn read(i:int):string;
native main {
 for(let n:int=0; n<COUNT; n=n+1) {
  let s:string=read(n);
  for(let j:int=-1; j<=196; j=j+1) {
   println(str_char_at(s,j)); println(s[j]);
  }
  println(s[9007199254740993]); println(str_char_at(s,-9223372036854775807));
 }
 return 0;
}'''.replace('COUNT',str(len(values)))
  bridge = 'const values='+json.dumps(values)+'; globalThis.ForgeNative={read:n=>values[n]};'
  expected = []
  for value in values:
   data = value.encode('utf-16','surrogatepass').decode('utf-16','replace').encode('utf-8')
   for j in range(-1,197):
    expected.extend([str(data[j] if 0 <= j < len(data) else -1)]*2)
   expected.extend(['-1','-1'])
  for setup in ('', 'TextEncoder.prototype.encodeInto = undefined;'):
   with self.subTest(setup=setup):
    result = self.compile_run(source, bridge=setup+bridge)
    self.assertEqual(result.returncode, 0, result.stderr)
    self.assertEqual(result.stdout.splitlines(), expected)
 def test_byte_index_ffi_coercion(self):
  source = '''import strings;
extern fn number(callback:int):int;
extern fn pointer():ptr;
extern fn boxed():string;
extern fn fractional():int;
fn callback():int { println(str_len("XYZ")); return str_char_at("AB",0); }
native main {
 let s:string="é😀";
 let n:int=number(callback);
 println(s[n]); println(str_char_at(s,n));
 let p:ptr=pointer(); println(p[1]);
 println(str_char_at(boxed(),0));
 println(s[fractional()]);
 return 0;
}'''
  bridge = '''globalThis.ForgeNative={
   number:fn=>({valueOf(){fn(); return 1;}}),
   pointer:()=>[17,42], boxed:()=>new String("é"), fractional:()=>0.5
  };'''
  result = self.compile_run(source, bridge=bridge)
  self.assertEqual(result.stdout.splitlines(), ['3','169','3','169','42','é'])
  self.assertNotEqual(result.returncode, 0)
  self.assertIn('TypeError', result.stderr)
 def test_byte_indices_across_loop_scopes(self):
  source = '''import strings;
extern fn text(i:int):string;
fn read_last(s:string, depth:int):int {
 while(s[191]>0) {
  if(depth>0) { println(read_last(text(1),0)); }
  return str_char_at(s,191);
 }
 return -1;
}
native main {
 let s:string=text(0);
 while(s[191]>0) {
  for(let i:int=0; i<2; i=i+1) {
   println(s[191]);
   { let s:string=text(1); println(str_char_at(s,191)); }
   println(s[191]);
   s=text(1);
  }
  s=text(2);
  println(s[1]); println(s[3]); println(s[191]);
  break;
 }
 for(let i:int=0; i<2; i=i+1) {
  s=text(i);
  println(read_last(s,1)); println(s[191]);
 }
 return 0;
}'''
  bridge = r'''const prefix='a'.repeat(190);
Object.defineProperty(Object.prototype, 'text', {value:prefix+'é', writable:true, configurable:true});
globalThis.ForgeNative={text:i=>[prefix+'é',prefix+'è','\ud800'][i]};'''
  result = self.compile_run(source, bridge=bridge)
  self.assertEqual(result.returncode, 0, result.stderr)
  self.assertEqual(result.stdout.splitlines(),
                   ['169','168','169', '168','168','168', '191','-1','-1',
                    '168','169','169', '168','168','168'])
 def test_indexed_module_owners_callbacks_and_shadowing(self):
  padding=''.join(f'fn filler_{i}():int{{return {i};}}' for i in range(32))
  helper=padding+'''fn target(x:int):int{return x+1;}
fn run():int{return target(41);}fn echo(target:string):string{return target;}
extern fn js_invoke(callback:int):int;
fn callback(x:int):int{return target(x);}fn call_callback():int{return js_invoke(callback);}'''
  peer=padding+'fn target(value:string):string{return value;}'
  source='import helper;import peer;'+padding+'''fn target(x:string):string{return x;}
native main{println(helper.run());println(helper.echo("shadow"));println(helper.call_callback());println(peer.target("peer"));println(target("global"));return 0;}'''
  r=self.compile_run(source,{'helper':helper,'peer':peer},'globalThis.ForgeNative={js_invoke:fn=>fn(41n)};')
  self.assertEqual(r.returncode,0,r.stderr);self.assertEqual(r.stdout,'42\nshadow\n42\npeer\nglobal\n')
 def test_large_module_function_restores_shadowed_callback(self):
  first = ''.join(f'let v{i}:int={i};\n' for i in range(64))
  probes = 'sum = sum + increment(v0);\n' * 8
  rest = ''.join(f'let v{i}:int={i};\n' for i in range(64, 1025))
  helper = '''extern fn invoke(callback:int):int;
fn increment(x:int):int { return x+1; }
fn run():int {
 let sum:int=0;
''' + first + probes + rest + '''
 { let increment:int=v1024; println(increment); }
 for(let increment:int=1; increment<3; increment=increment+1) {
   sum=sum+increment;
 }
 return sum+invoke(increment);
}'''
  result = self.compile_run('import helper; native main { println(helper.run()); return 0; }',
                            {'helper': helper}, 'globalThis.ForgeNative={invoke:f=>f(40n)};')
  self.assertEqual(result.returncode, 0, result.stderr)
  self.assertEqual(result.stdout, '1024\n52\n')
 def test_scoped_views_and_builder_bytes(self):
  r=self.compile_run('import strings;native main{let v: int=str_view("한글😀");println(str_view_len(v));println(str_view_at(v,0));println(str_view_at(v,9));println(str_view_at(v,-1));let b: int=str_builder();str_builder_append(b,"한글");let first: string=str_builder_finish(b);str_builder_char(b,240);str_builder_char(b,159);str_builder_char(b,152);str_builder_char(b,128);println(str_builder_finish(b));println(first);println(str_builder_char(b,0));println(str_builder_char(b,256));str_reset_arena();println(str_view_len(v));let next: int=str_builder();str_builder_append(next,"reset");println(str_builder_finish(next));return 0;}')
  self.assertEqual(r.returncode,0,r.stderr);self.assertEqual(r.stdout.splitlines(),['10','237','128','-1','한글😀','한글','0','0','0','reset'])
 def test_indexed_constants_keep_shadowing(self):
  constants=''.join(f'const K_{i}={i};' for i in range(64))
  warm=''.join(f'fn warm_{i}():int{{return K_63;}}' for i in range(20))
  r=self.compile_run(constants+warm+'''const TEXT="constant";
fn show(TEXT:string):string{return TEXT;}
native main{println(warm_19());println(K_63);
println(show("parameter"));{let TEXT:int=9;println(TEXT);}println(TEXT);return 0;}''')
  self.assertEqual(r.returncode,0,r.stderr);self.assertEqual(r.stdout,'63\n63\nparameter\n9\nconstant\n')
 def test_builder_with_capacity(self):
  r=self.compile_run('import strings;native main{let b: int=str_builder_with_capacity(3);println(str_builder_char(b,65));str_builder_char(b,66);str_builder_char(b,67);println(str_builder_finish(b));let invalid: int=str_builder_with_capacity(-1);println(invalid);return 0;}')
  self.assertEqual(r.returncode,0,r.stderr);self.assertEqual(r.stdout.splitlines(),['1','ABC','0'])
 def test_builder_finish_take(self):
  r=self.compile_run('import strings;native main{let b: int=str_builder_with_capacity(3);str_builder_append(b,"ABC");let saved: string=str_builder_finish_take(b);str_builder_char(b,68);println(saved);println(str_builder_finish(b));println(str_builder_finish_take(b));return 0;}')
  self.assertEqual(r.returncode,0,r.stderr);self.assertEqual(r.stdout.splitlines(),['ABC','D','D'])
 def test_cached_length_immutable_view_append(self):
  r=self.compile_run('import strings;native main{let first: int=str_view("A");let second: int=str_view_append_byte(first,200);println(str_view_len(second));println(str_view_at(second,1));println(str_view_at(second,2));println(str_view_sub(second,0,9223372036854775807));let nul: int=str_view_append_byte(second,0);println(str_view_sub(nul,0,9223372036854775807));println(str_view_len(first));println(str_view_append_byte(0,65));return 0;}')
  self.assertEqual(r.returncode,0,r.stderr);self.assertEqual(r.stdout.splitlines(),['3','195','136','AÈ','AÈ','1','0'])
 def test_view_builder_nul_terminated_ffi(self):
  r=self.compile_run('import strings;import helper;native main{let s: string=helper.read();let v: int=str_view(s);println(str_view_len(v));println(str_view_sub(v,0,9223372036854775807));println(str_view_matches(v,0,s));println(str_view_matches(v,1,"suffix"));let b: int=str_builder();str_builder_append_view(b,v,0,9223372036854775807);println(str_builder_finish(b));return 0;}',{'helper':'extern fn js_read(): string;fn read(): string{return js_read();}'},'globalThis.ForgeNative={js_read:()=>"a"+String.fromCharCode(0)+"suffix"};')
  self.assertEqual(r.returncode,0,r.stderr);self.assertEqual(r.stdout.splitlines(),['1','a','1','0','a'])
 def test_string_lengths_and_builder_appends(self):
  values = ['', 'a'*63, 'b'*64, 'c'*65, 'x'*62+'😀', 'y'*63+'한',
            '한'*64, 'A\0é😀', '\0ignored', 'é한😀', '\ud800Z\udfff']
  bridge = 'const values='+json.dumps(values)+'; globalThis.ForgeNative={read:i=>values[i]};'
  source = '''import strings;
extern fn read(i:int):string;
native main {
 let b:int=str_builder_with_capacity(1);
 for(let i:int=0; i<COUNT; i=i+1) {
  let s:string=read(i);
  println(str_len(s));
  println(str_builder_append(b,s)==b);
 }
 println(str_builder_finish(b));
 return 0;
}'''.replace('COUNT',str(len(values)))
  expected = []
  chunks = []
  for value in values:
   # TextEncoder replaces each unpaired surrogate with U+FFFD.
   text = value.encode('utf-16', 'surrogatepass').decode('utf-16', 'replace')
   expected.extend([str(len(text.encode('utf-8'))), '1'])
   chunks.append(text.partition('\0')[0])
  for setup in ('', 'TextEncoder.prototype.encodeInto = undefined;'):
   with self.subTest(setup=setup):
    result = self.compile_run(source, bridge=setup+bridge)
    self.assertEqual(result.returncode, 0, result.stderr)
    self.assertEqual(result.stdout.splitlines(), expected+[''.join(chunks)])
 def test_medium_utf8_lengths_and_substring_scratch(self) -> None:
  source = '''import strings;
extern fn verify(length:int, slice:int):int;
fn size(s:string):int { return str_len(s); }
fn part(s:string, start:int, count:int):string { return str_sub(s,start,count); }
native main { verify(size,part); return 0; }'''
  bridge = r'''const assert=require('node:assert/strict');
globalThis.ForgeNative={verify(size,part){
 const text='a'.repeat(9000)+'😀Z';
 const dense='界'.repeat(2729)+'\ud800';
 assert.equal(size(dense),8190n);
 assert.equal(size(dense+'界'),8193n);
 const tail=part(text,8999n,6n);
 assert.equal(size('a'.repeat(65)+'\0é😀'),72n);
 assert.equal(part('x'.repeat(65),190n,9n),'');
 assert.equal(tail,'a😀Z');
 let coercions=0;
 const ffi={get length(){throw Error('read FFI length');},
            toString(){coercions++;return dense;}};
 assert.equal(size(ffi),8190n);
 assert.equal(coercions,1);
 return 0n;
}};'''
  for setup in ('', 'TextEncoder.prototype.encodeInto=undefined;'):
   with self.subTest(setup=setup):
    result = self.compile_run(source, bridge=setup+bridge)
    self.assertEqual(result.returncode, 0, result.stderr)
 def test_string_ffi_coercion_before_invalid_builder(self):
  source = '''import strings;
extern fn read():string;
native main {
 let s:string=read();
 println(str_len(s));
 println(str_builder_append(0,s));
 return 0;
}'''
  bridge = '''globalThis.ForgeNative={read:()=>({
   toString(){console.log("coerced"); return "é";},
   indexOf(){throw new Error("observed invalid-builder input");}
  })};'''
  result = self.compile_run(source, bridge=bridge)
  self.assertNotEqual(result.returncode, 0)
  self.assertEqual(result.stdout, 'coerced\n2\n')
  self.assertIn('Error: observed invalid-builder input', result.stderr)
 def test_mixed_utf8_prefixes_and_encoder_fallback(self):
  source = r'''import strings;
native main {
 let view: int = str_view("xAB서울😀");
 println(str_view_matches(view,1,"AB서울😀"));
 println(str_view_matches(view,1,"AB서X"));
 println(str_view_matches(view,2,"B서\0ignored"));
 println(str_view_matches(view,1,"AB서울😀!"));
 println(str_view_matches(view,4,"서울"));
 return 0;
}'''
  for setup in ('', 'TextEncoder.prototype.encodeInto = undefined;'):
   with self.subTest(setup=setup):
    result = self.compile_run(source, bridge=setup)
    self.assertEqual(result.returncode, 0, result.stderr)
    self.assertEqual(result.stdout.splitlines(), ['1','0','1','0','0'])
 def test_view_indices_outside_number_precision(self):
  result = self.compile_run('''import strings;
native main {
 let view: int = str_view("한");
 println(str_view_at(view,2));
 println(str_view_at(view,3));
 println(str_view_at(view,9007199254740993));
 println(str_view_at(view,-9223372036854775807));
 return 0;
}''')
  self.assertEqual(result.returncode, 0, result.stderr)
  self.assertEqual(result.stdout.splitlines(), ['156','-1','-1','-1'])
 def test_builder_invalid_utf8_rejected(self):
  r=self.compile_run('import strings;native main{let b: int=str_builder();str_builder_char(b,255);println(str_builder_finish(b));return 0;}')
  self.assertNotEqual(r.returncode,0)
 def test_decoded_escapes_are_not_interpreted_twice(self):
  r=self.compile_run(r'import strings;native main{println("literal\\n");println("actual\nnewline");println("quote\"slash\\");return 0;}')
  self.assertEqual(r.returncode,0,r.stderr);self.assertEqual(r.stdout,'literal\\n\nactual\nnewline\nquote"slash\\\n')
 def test_view_ranges_matches_growth_and_snapshots(self):
  r=self.compile_run('''import strings;native main{
let v: int=str_view("한글😀");println(str_view_sub(v,3,3));println(str_view_sub(v,6,9223372036854775807));println(str_view_sub(v,9223372036854775807,1));println(str_view_sub(v,-1,1));println(str_view_sub(0,0,1));println(str_view_matches(v,3,"글"));println(str_view_matches(v,6,"😀!"));println(str_view_matches(v,10,""));println(str_view_matches(v,11,""));println(str_view_matches(v,-1,""));
let b: int=str_builder();str_builder_append_view(b,v,3,3);let snapshot: string=str_builder_finish(b);let saved: int=str_view(snapshot);str_builder_append_view(b,v,6,1);str_builder_append_view(b,v,7,9223372036854775807);println(str_builder_append_view(b,v,-1,1));println(str_builder_append_view(b,v,0,-1));println(str_builder_append_view(b,0,0,1));println(str_builder_finish(b));let i: int=0;while(i<1000){str_builder_append_view(b,saved,0,3);i=i+1;}println(str_len(str_builder_finish(b)));println(snapshot);str_reset_arena();println(str_view_matches(v,0,""));println(str_builder_append_view(b,saved,0,1));return 0;}''')
  self.assertEqual(r.returncode,0,r.stderr);self.assertEqual(r.stdout.splitlines(),['글','😀','','null','null','1','0','1','0','0','0','0','0','글😀','3007','글','0','0'])
 def test_view_sub_invalid_utf8_rejected(self):
  r=self.compile_run('import strings;native main{let v: int=str_view("😀");println(str_view_sub(v,0,1));return 0;}')
  self.assertNotEqual(r.returncode,0)
 def test_zero_division(self):
  r=self.compile_run('fn divide(x: int): int{return 1/x;}native main{println(divide(0));return 0;}');self.assertNotEqual(r.returncode,0)
 def test_unsupported_native_rejected(self):
  with tempfile.TemporaryDirectory() as d:
   p=pathlib.Path(d);(p/'main.fg').write_text('import tcp;native main{tcp_listen(8080);return 0;}')
   r=subprocess.run([str(FORGE),str(p/'main.fg'),'--emit-js','-o',str(p/'main.js')],capture_output=True,text=True);self.assertNotEqual(r.returncode,0)
if __name__=='__main__':unittest.main()
