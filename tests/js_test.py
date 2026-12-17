#!/usr/bin/env python3
import pathlib,subprocess,tempfile,unittest,sys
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
 def test_implicit_io_requires_native_backend_but_declared_prints_run(self):
  with tempfile.TemporaryDirectory() as directory:
   path=pathlib.Path(directory);source=path/'main.fg';js=path/'main.js'
   for prefix in ('','import io;'):
    source.write_text(prefix+'native main {print_int(42);}')
    js.write_text('previous output')
    result=subprocess.run([FORGE,source,'--emit-js','-o',js],capture_output=True,text=True)
    self.assertNotEqual(result.returncode,0)
    self.assertIn("does not support native function 'fr_print_int'",result.stderr)
    self.assertEqual(js.read_text(),'previous output')
  result=self.compile_run('import helper;extern fn print_int(n:int):int;'
                          'native main{println(print_int(1));println(helper.run());}',
                          {'helper':'fn print_int(n:int):int{return n+5;}fn run():int{return print_int(2);}'},
                          'globalThis.ForgeNative={print_int:n=>n+3n};')
  self.assertEqual(result.returncode,0,result.stderr);self.assertEqual(result.stdout,'4\n7\n')
 def test_declared_println_uses_extern_and_module_signatures(self):
  result=self.compile_run(
      'import helper;extern fn println(n:int):int;extern fn report(n:int):void;'
      'native main{report(println(3));report(helper.read(5));}',
      {'helper':'fn println(n:int):int{return n+7;}fn read(println:int):int{return println(println);}'},
      'globalThis.ForgeNative={println:n=>n+91n,report:n=>console.log(String(n))};')
  self.assertEqual(result.returncode,0,result.stderr);self.assertEqual(result.stdout,'94\n12\n')
 def test_callbacks_and_forward_calls(self):
  r=self.compile_run('import helper;native main { helper.start(helper.callback);return 0; }',{'helper':'extern fn js_start(callback: int): int;fn start(callback: int): int{return js_start(callback);}fn callback(value: int): int{println(value);return value;} '},'globalThis.ForgeNative={js_start:fn=>fn(7n)};')
  self.assertEqual(r.returncode,0,r.stderr);self.assertEqual(r.stdout.strip(),'7')
 def test_transitive_string_runtime_and_core_index(self):
  result=self.compile_run('import helper;native main{let s:string="é";println(s[1]);println(helper.size(s));}',
      {'helper':'import strings;fn size(s:string):int{return str_len(s);}'})
  self.assertEqual(result.returncode,0,result.stderr)
  self.assertEqual(result.stdout,'169\n2\n')
 def test_distinct_module_symbols_and_quoted_path_basename(self):
  long_name='quarterly_'*30+'result'
  modules={'user':'fn profile_total():int{return 11;}',
           'user_profile':'fn total():int{return 27;}'+f'fn {long_name}(total:int):int{{return total()+total;}}',
           'month-end notes':'const PERIOD=2;fn score():int{return PERIOD;}fn read():int{return score();}'}
  result=self.compile_run('import user;import user_profile;import "month-end notes.fg";'
                          f'native main{{println(user.profile_total()+user_profile.{long_name}(2)+PERIOD);}}',
                          modules)
  self.assertEqual(result.returncode,0,result.stderr)
  self.assertEqual(result.stdout,'42\n')
 def test_literal_unicode_line_separators(self):
  with tempfile.TemporaryDirectory() as d:
   text='café\u2028끝\u2029'
   source=pathlib.Path(d)/'sample.fg'
   source.write_text(f'native main{{println("{text}");}}')
   js=source.with_suffix('.js')
   result=subprocess.run([FORGE,source,'--emit-js','-o',js],capture_output=True,text=True)
   self.assertEqual(result.returncode,0,result.stderr)
   self.assertIn(r'\u2028끝\u2029',js.read_text())
   result=subprocess.run(['node',js],capture_output=True,text=True)
   self.assertEqual(result.returncode,0,result.stderr)
   self.assertEqual(result.stdout,text+'\n')
 def test_owned_string_moves_and_shadowed_initializers(self):
  r=self.compile_run('''native main {
    own let s="before";let alias:string=s;
    {println(s);own let s=move(s);own let dest=move s;println(dest);}
    s="next";for(own let s=move s;1;s="unused"){println(s);break;}
    println(alias);s="after";println(s);
  }''')
  self.assertEqual(r.returncode,0,r.stderr)
  self.assertEqual(r.stdout.splitlines(),['before','before','next','before','after'])
 def test_large_scope_shadow_and_restore(self):
  locals_ = ''.join(f'let pad{i}:int={i};' for i in range(1021))
  body = ('let x:int=7;' + locals_ + 'x=x+x;x=x+x;x=x+x;'
          'for(let x:int=x+1;x<60;x=x+1){let x:int=x+1;println(x);}return x;')
  result = self.compile_run('fn work():int{' + body + '}native main{println(work());}')
  self.assertEqual(result.returncode, 0, result.stderr)
  self.assertEqual(result.stdout.splitlines(), ['58', '59', '60', '56'])
 def test_mixed_float_and_strings(self):
  r=self.compile_run('import strings; native main {println(1.5+2);println(str_len("한글"));println(str_char_at("한글",0));println(str_char_at("a",9));println(str_sub("한글",3,3));return 0;}')
  self.assertEqual(r.returncode,0,r.stderr);self.assertEqual(r.stdout.splitlines(),['3.5','6','237','-1','글'])
 def test_null_string_and_pointer_indexing(self):
  result = self.compile_run('''import strings;
extern fn missing():string;
extern fn words():ptr;
extern fn text():string;
const MISSING_BYTE=missing()[0];
native main {
 println(missing()[0]);println(str_char_at(missing(),0));println(words()[1]);
 let s:string=text();println(str_len(s));println(s[1]);println(s[2]);println(s[3]);
 println(MISSING_BYTE);
}''', bridge='''globalThis.ForgeNative={
 missing:()=>null, words:()=>[11n,22n], text:()=>"a"+String.fromCharCode(0)+"é"
};''')
  self.assertEqual(result.returncode, 0, result.stderr)
  self.assertEqual(result.stdout.splitlines(), ['-1','-1','22','4','0','195','169','-1'])
 def test_pointer_index_accepts_host_strings_without_imports(self):
  result = self.compile_run(
      'extern fn read(k:int):ptr;fn pick(k:int):int{return read(k)[1];}'
      'native main{println(pick(0));println(pick(1));}',
      bridge='globalThis.ForgeNative={read:k=>k===0n?"é":[3n,7n]};')
  self.assertEqual(result.returncode,0,result.stderr)
  self.assertEqual(result.stdout,'169\n7\n')
 def test_declared_floats_convert_integer_and_boolean_values(self) -> None:
  result = self.compile_run('''import math;
fn half(x: float): float {return x/2;}
fn integer_return(): float {return 5;}
fn bool_return(): float {return int(true);}
fn once(): int {println("once");return 5;}
native main {
 let x: float=5;println(x/2==2.5);
 x=7;println(x/2==3.5);
 {let x: int=9;x=5;println(x/2==2);}
 x=9;println(x/2==4.5);
 {let x: float=5;x=7;println(x/2==3.5);}
 println(half(5)==2.5);println(half(int(true))==0.5);
 println(integer_return()/2==2.5);println(bool_return()/2==0.5);
 let flag: float=int(true);println(flag/2==0.5);
 for(let i: float=1;i<4;i=3){
  println((i==1 && i/2==0.5)||(i==3 && i/2==1.5));if(i==3){break;}
 }
 println(abs_f(-5)/2==2.5);println(half(once())==2.5);
 return 0;
}''')
  self.assertEqual(result.returncode, 0, result.stderr)
  self.assertEqual(result.stdout.splitlines(), ['1'] * 13 + ['once', '1'])
 def test_float_module_callbacks_and_extern_boundaries(self) -> None:
  result = self.compile_run('''import helper;
native main {println(helper.half(5)==2.5);println(helper.run()==2.5);return 0;}''',
   {'helper': '''extern fn js_half(x: float): float;
extern fn js_invoke(callback: int): float;
fn callback(x: float): float {return x/2;}
fn half(x: int): float {return js_half(x);}
fn run(): float {return js_invoke(callback)/2;}'''},
   '''globalThis.ForgeNative={
js_half:x=>{if(typeof x!=='number')throw new Error('float argument is not Number');return x/2;},
js_invoke:fn=>{if(fn(5n)!==2.5)throw new Error('float callback argument is not converted');return 5n;}
};''')
  self.assertEqual(result.returncode, 0, result.stderr)
  self.assertEqual(result.stdout.splitlines(), ['1', '1'])
 def test_lexical_shared_borrows(self):
  result=self.compile_run('''import strings;native main{
    own let s="ab";
    {borrow let v=s;borrow let also=v;println(str_len(also));}
    for(borrow let s=s;s[0]==97;){println(s);break;}
    s="changed";println(s);
  }''')
  self.assertEqual(result.returncode,0,result.stderr)
  self.assertEqual(result.stdout.splitlines(),['2','ab','changed'])
 def test_parameter_shadowing_module_function(self):
  r=self.compile_run('import helper;native main{println(helper.text("value"));return 0;}',{'helper':'fn text(text: string): string {let read: string=text;return read;}fn read(): string{return "wrong";}'})
  self.assertEqual(r.returncode,0,r.stderr);self.assertEqual(r.stdout.strip(),"value")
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
 def test_string_reads_preserve_bridge_coercion_with_and_without_weakref(self):
  source=('import strings;import bridge;native main{let s:string=bridge.read();'
          'println(str_len(s));println(str_len(s));let text:string="é";println(text[1]);}')
  bridge=('let calls=0;const value={toString(){return ++calls===1?"AB":"한";}};'
          'globalThis.ForgeNative={read_value:()=>value};')
  modules={'bridge':'extern fn read_value():string;fn read():string{return read_value();}'}
  for setup in ('','globalThis.WeakRef=undefined;'):
   with self.subTest(setup=setup):
    result=self.compile_run(source,modules,setup+bridge)
    self.assertEqual(result.returncode,0,result.stderr)
    self.assertEqual(result.stdout,'2\n3\n169\n')

 def test_utf8_cache_reuses_only_complete_encodings(self):
  source='''import strings;extern fn attempt(callback:int):int;
fn length(s:string):int{return str_len(s);}
native main {
 let a:string="abc";let b:string="def";let snapshot:int=str_view(a);
 println(a[0]);println(b[1]);println(attempt(length));println(a[0]);
 println(str_len("été"));println(str_char_at("été",1));println(str_sub("été",0,2));
 println(str_view_at(snapshot,0));println(str_len("xyz"));println(str_len("uvw"));
 println(str_char_at("uvw",3));println(str_len("漢字語"));
}'''
  bridge="globalThis.ForgeNative={attempt:cb=>{try{return cb('zzz');}catch{return -1n;}}};"
  setups=[('', '3'), ('TextEncoder.prototype.encodeInto=undefined;', '3'),
          ("const encode=TextEncoder.prototype.encodeInto;let first=true;"
           "TextEncoder.prototype.encodeInto=function(s,b){if(first){first=false;b[0]=120;throw Error();}"
           "return encode.call(this,s,b);};", '-1')]
  for setup, expected in setups:
   with self.subTest(setup=setup):
    result=self.compile_run(source,bridge=setup+bridge)
    self.assertEqual(result.returncode,0,result.stderr)
    self.assertEqual(result.stdout,f'97\n101\n{expected}\n97\n5\n169\né\n97\n3\n3\n-1\n9\n')
 def test_quote_preserves_utf8_boundaries_and_controls(self):
  with tempfile.TemporaryDirectory() as directory:
   path=pathlib.Path(directory);source=path/'main.fg';js=path/'main.js'
   edges=range(248,259)
   literals=''.join(f'let e{n}:string="'+'x'*n+r'\0'+'\u2028'+r'\\\"";'
                    f'println(e{n}[{n}]);println(e{n}[{n+1}]);'
                    f'println(e{n}[{n+3}]);println(e{n}[{n+4}]);println(e{n}[{n+5}]);'
                    for n in edges)
   source.write_bytes((
       b'const TRUNC="truncated \xe2\x80";const MISS="near \xe2\x81\xa8";'
       + ('native main{let control:string="\\\"\\\\\\0\\n\\t\\r\\a\\b\\f\\v";'
          'let separators:string="left\u2028middle\u2029right";'
          'println(control[0]);println(control[1]);println(control[2]);println(control[3]);'
          'println(control[4]);println(control[5]);println(control[6]);println(control[7]);'
          'println(control[8]);println(control[9]);println(separators);'+literals+'}').encode()))
   result=subprocess.run([FORGE,source,'--emit-js','-o',js],capture_output=True,text=True)
   self.assertEqual(result.returncode,0,result.stderr)
   emitted=js.read_bytes()
   self.assertIn(b'"truncated \xe2\x80"',emitted)
   self.assertIn(b'"near \xe2\x81\xa8"',emitted)
   self.assertIn(b'"left\\u2028middle\\u2029right"',emitted)
   self.assertIn(b'"'+b'x'*248+b'\\u0000\\u2028\\\\\\""',emitted)
   result=subprocess.run(['node',js],capture_output=True,text=True)
   self.assertEqual(result.returncode,0,result.stderr)
   prefix='34\n92\n0\n10\n9\n13\n7\n8\n12\n11\nleft\u2028middle\u2029right\n'
   self.assertEqual(result.stdout,prefix+'0\n226\n168\n92\n34\n'*len(edges))
if __name__=='__main__':unittest.main()
