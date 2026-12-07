#!/usr/bin/env python3
# Usage: check_cue_layouts.py <path to titan-cuecheck> [work dir]
# Builds synthetic BIN/CUE images and checks the loader's FAD mapping against the Red Book layout.
import os, struct, subprocess, sys
OUT=sys.argv[2] if len(sys.argv) > 2 else 'cuecheck-cases'
def bcd(v): return (v//10)<<4 | (v%10)
def msf(n): return '%02d:%02d:%02d'%(n//4500,(n//75)%60,n%75)
def sector(kind, fad):
    b=bytearray(2352)
    if kind!='AUDIO':
        b[0:12]=bytes([0]+[0xFF]*10+[0])
        b[12:16]=bytes([bcd(fad//4500),bcd((fad//75)%60),bcd(fad%75),2 if kind.startswith('MODE2') else 1])
    for i in range(30,2352): b[i]=(fad+i)&0xFF
    b[24:28]=struct.pack('<I',fad)
    return bytes(b)
def build(name, files):
    """files: list of (filename, [tracks]); track = dict(num, kind, pregap, idx0 (sectors before idx1 in file, or None), length (sectors from idx01), flags)"""
    d=os.path.join(OUT,name); os.makedirs(d,exist_ok=True)
    cue=[]; expect={}  # fad -> marker
    fad=150; tracks=[]
    for fname,trks in files:
        data=bytearray(); cue.append('FILE "%s" BINARY'%fname)
        for t in trks:
            cue.append('  TRACK %02d %s'%(t['num'],t['kind']))
            if t.get('flags'): cue.append('    FLAGS '+t['flags'])
            start=fad
            if t.get('pregap'):
                cue.append('    PREGAP '+msf(t['pregap']))
                for _ in range(t['pregap']): expect[fad]=0; fad+=1
            filepos=len(data)//2352
            if t.get('idx0') is not None:
                cue.append('    INDEX 00 '+msf(filepos))
                for _ in range(t['idx0']):
                    data+=sector(t['kind'],fad); expect[fad]=fad; fad+=1
                filepos=len(data)//2352
            cue.append('    INDEX 01 '+msf(filepos))
            idx1=fad
            for _ in range(t['length']):
                data+=sector(t['kind'],fad); expect[fad]=fad; fad+=1
            tracks.append((t['num'],start,idx1,fad-1))
        open(os.path.join(d,fname),'wb').write(data)
    open(os.path.join(d,'disc.cue'),'w').write('\r\n'.join(cue)+'\r\n')
    return d,tracks,expect
def check(name, files):
    d,tracks,expect=build(name,files)
    r=subprocess.run([sys.argv[1],os.path.join(d,'disc.cue')],capture_output=True,text=True,timeout=20) if True else None
    got={}; gt={}
    for l in r.stdout.splitlines():
        p=l.split()
        if p[0]=='TRACK': gt[int(p[1])]=tuple(int(x.split('=')[1]) for x in p[2:])
        elif p[0]=='S':
            got[int(p[1])]=int(p[2])
            if len(got)>200000: break
        elif p[0]=='LOADFAIL': print(name,'LOAD FAILED',r.stderr.strip()); return False
    ok=True
    for num,start,idx1,end in tracks:
        g=gt.get(num)
        if g!=(start,idx1,end):
            ok=False; print(f'  {name}: track {num} expected start/idx01/end {start}/{idx1}/{end}, got {g}')
    bad=[(f,expect[f],got.get(f)) for f in sorted(expect) if got.get(f)!=expect[f]]
    if bad: ok=False; print(f'  {name}: {len(bad)} sectors wrong, first {bad[:3]}')
    print(name,'OK' if ok else 'FAIL'); return ok
M1,M2,AU='MODE1/2352','MODE2/2352','AUDIO'
cases={
 'single_data': [('a.bin',[dict(num=1,kind=M1,length=300)])],
 'redump_multi': [('t1.bin',[dict(num=1,kind=M1,length=300)]),('t2.bin',[dict(num=2,kind=AU,idx0=150,length=200)]),('t3.bin',[dict(num=3,kind=AU,idx0=150,length=120)])],
 'single_pregap_first_audio': [('a.bin',[dict(num=1,kind=M1,length=300),dict(num=2,kind=AU,pregap=150,length=200),dict(num=3,kind=AU,idx0=150,length=100)])],
 'imgburn_two_data': [('a.bin',[dict(num=1,kind=M1,length=300),dict(num=2,kind=M2,pregap=150,idx0=150,length=200),dict(num=3,kind=AU,idx0=150,length=120),dict(num=4,kind=AU,idx0=150,length=90)])],
 'virtua_racing': [('a.bin',[dict(num=1,kind=M1,length=300),dict(num=2,kind=AU,flags='DCP',pregap=150,idx0=75,length=200)]+[dict(num=n,kind=AU,flags='DCP',idx0=150,length=60+n) for n in range(3,8)])],
 'pregaps_everywhere': [('a.bin',[dict(num=1,kind=M1,length=300),dict(num=2,kind=AU,pregap=150,length=100),dict(num=3,kind=AU,pregap=75,idx0=30,length=100),dict(num=4,kind=AU,pregap=10,length=50)])],
 'multi_file_pregap': [('t1.bin',[dict(num=1,kind=M1,length=300)]),('t2.bin',[dict(num=2,kind=AU,pregap=150,length=200)]),('t3.bin',[dict(num=3,kind=AU,pregap=150,idx0=20,length=120)])],
}
res=[check(k,v) for k,v in cases.items()]
sys.exit(0 if all(res) else 1)
