#!/usr/bin/env python3
"""Clock-controlled actual cellPad HLE; no live game or physical controller."""
import argparse,json,os,pathlib,shlex,subprocess,sys,tempfile
r=pathlib.Path(__file__).resolve().parents[1]
p=argparse.ArgumentParser();p.add_argument('--output-dir',type=pathlib.Path);a=p.parse_args()
if os.name=='nt':print('SKIP: clock-controlled SDL HLE fixture uses POSIX toolchain');raise SystemExit(0)
temporary=None if a.output_dir else tempfile.TemporaryDirectory(prefix='pad-report-fixture-')
o=a.output_dir.resolve() if a.output_dir else pathlib.Path(temporary.name)
o.mkdir(parents=True,exist_ok=True)
link=['-Wl,-dead_strip'] if sys.platform=='darwin' else ['-Wl,--gc-sections','-pthread','-lm']
cmd=[os.environ.get('CC','cc'),'-std=gnu17','-O2','-UNDEBUG','-ffunction-sections','-fdata-sections',*link,'-I'+str(r/'include'),'-I'+subprocess.check_output(['sdl2-config','--prefix'],text=True).strip()+'/include',*shlex.split(subprocess.check_output(['sdl2-config','--cflags'],text=True)),str(r/'libs/input/tests/test_pad_file_reports.c'),*shlex.split(subprocess.check_output(['sdl2-config','--libs'],text=True)),'-o',str(o/'fixture')]
(o/'build-argv.json').write_text(json.dumps(cmd,indent=2)+'\n')
b=subprocess.run(cmd,capture_output=True,text=True,timeout=30)
(o/'build.stdout').write_text(b.stdout);(o/'build.stderr').write_text(b.stderr)
assert not b.returncode,b.stdout+b.stderr
env={k:v for k,v in os.environ.items() if not k.startswith(('PAD_','YDKJ_','PS3_FTRACE'))}
ok=True
for mode in ('drains','default','ports-clear','physical','pressure-sensor','always','other-inputs','bench','bench-r2'):
    with tempfile.TemporaryDirectory(prefix='pad-reports-') as d:
        argv=[str(o/'fixture'),mode,str(pathlib.Path(d)/'pad.txt')]
        (o/(mode+'.argv.json')).write_text(json.dumps(argv)+'\n')
        trace=pathlib.Path(d)/'trace.txt'
        trial=env.copy()
        if sys.platform.startswith('linux') and mode in ('bench','bench-r2'):
            trial['PS3_FTRACE']=f'0:2:{trace}'
        x=subprocess.run(argv,env=trial,capture_output=True,text=True,timeout=5)
        (o/(mode+'.stdout')).write_text(x.stdout);(o/(mode+'.stderr')).write_text(x.stderr)
        print(mode,x.returncode,x.stdout.strip(),flush=True);ok=ok and not x.returncode
        markers=[line for line in x.stdout.splitlines() if line.startswith('[bench] pad-report ')]
        expected={'bench':['[bench] pad-report mask=0x4000 flip=17'],
                  'bench-r2':['[bench] pad-report mask=0x0200 flip=17']}
        assert markers == expected.get(mode, []), markers
        if sys.platform.startswith('linux'):
            if mode=='bench-r2':
                marks=[line.split() for line in trace.read_text().splitlines()
                       if line.startswith('16 ')]
                assert len(marks)==1 and marks[0][:4]==['16','0','2','11'], marks
                t0,t1=map(float,marks[0][4:])
                assert 0<t0==t1, marks
            elif mode=='bench':
                assert not trace.exists() or '\n16 ' not in trace.read_text()
if not ok:raise SystemExit(1)
if temporary:temporary.cleanup()
