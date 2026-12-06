#!/usr/bin/env python3
"""Deterministic headless regression fixtures for contour-factor-cli.
Run structural tests under heavy.lock; render verification under verify.lock.
"""
import json, subprocess, sys, re
from pathlib import Path
import pikepdf as p
CLI, OUT = sys.argv[1], Path(sys.argv[2]); OUT.mkdir(parents=True,exist_ok=True)
N,D,A = p.Name,p.Dictionary,p.Array
# A curved ring with an inner hole, a curved e-like component, and two-hole 8.
def outline(x, kind):
    def pt(a,b): return f'{x+a:.9f} {b:.9f}'
    s=f'{pt(0,0)} m {pt(0,9)} {pt(8,9)} {pt(8,0)} c {pt(8,-9)} {pt(0,-9)} {pt(0,0)} c h '
    s+=f'{pt(2,0)} m {pt(2,-5)} {pt(6,-5)} {pt(6,0)} c {pt(6,5)} {pt(2,5)} {pt(2,0)} c h '
    if kind==2: s+=f'{pt(3,0)} m {pt(3,1)} {pt(5,1)} {pt(5,0)} c {pt(5,-1)} {pt(3,-1)} {pt(3,0)} c h '
    if kind==1: s+=f'{pt(9,0)} m {pt(10,1)} {pt(11,1)} {pt(12,0)} c h '
    return s
body=''.join(outline(10+i*13+.123456789, i%3)+'f*\n' for i in range(90))
rows=[]
def run(name,content=body,extra=None,want=True):
    pdf=p.Pdf.new();pg=pdf.add_blank_page(page_size=(1200,100));pg.Resources=D();pg.Contents=pdf.make_stream(content.encode());
    pdf.docinfo['/Title']='Contour regression';pdf.Root.Names=D(EmbeddedFiles=D(Names=A()))
    if extra: extra(pdf,pg)
    src=OUT/(name+'.pdf');dest=OUT/(name+'-factored.pdf');base=OUT/(name+'-baseline.pdf')
    pdf.save(src)
    r=subprocess.run([CLI,'minify-factor' if name=='prepacked' else 'factor',str(src),str(dest)],capture_output=True,text=True,check=True)
    subprocess.run([CLI,'minify-baseline' if name=='prepacked' else 'baseline',str(src),str(base)],capture_output=True,check=True)
    calls=int(re.search(r'calls=(\d+)',r.stdout)[1]);assert (calls>0)==want,(name,r.stdout)
    assert dest.stat().st_size<=base.stat().st_size,(name,'grew')
    a,b=p.Pdf.open(src),p.Pdf.open(dest)
    assert dict(a.docinfo)==dict(b.docinfo)
    assert a.Root.Names.unparse()==b.Root.Names.unparse()
    if not want:
        def contents(pg):
            c=pg.Contents
            return [x.read_bytes() for x in c] if isinstance(c,p.Array) else [c.read_bytes()]
        assert contents(a.pages[0])==contents(b.pages[0]),name
    for k in ('/StructTreeRoot','/AcroForm'):
        assert (k in a.Root)==(k in b.Root)
    if name=='marked':
        def tags(pg): return [(str(t.operator),str(t.operands)) for t in p.parse_content_stream(pg) if str(t.operator) in ('BDC','BMC','EMC')]
        assert tags(a.pages[0])==tags(b.pages[0])
    if want:
        forms=[x for x in b.pages[0].Resources.XObject.values() if x.read_bytes()!=b'q Q'];assert all(x.Resources==D() for x in forms)
        assert any(b'0 0 m' in x.read_bytes() for x in forms)
        assert all(b'f*' in x.read_bytes() for x in forms)
        if name!='lines-only': assert any(x.read_bytes().count(b' m')>=2 for x in forms),name
        assert b'.123456789' in b.pages[0].Contents.read_bytes(),'exact anchor lost'
    rows.append(dict(name=name,calls=calls,baseline=base.stat().st_size,after=dest.stat().st_size,log=r.stdout.strip()))
run('holes-exact')
run('prepacked')
def collision(pdf,pg):
    f=pdf.make_stream(b'q Q');f.Type=N.XObject;f.Subtype=N.Form;f.BBox=A([0,0,1,1]);f.Resources=D()
    pg.Resources=D(XObject=D(PFG0=f))
run('resource-collision',extra=collision)
lines=''
for i in range(90):
    x=10+i*13+.123456789
    lines+=f'{x:.9f} 0 m '+' '.join(f'{x+a:.9f} {b} l' for a,b in [(1,3),(2,0),(3,3),(4,0),(5,3),(6,0),(7,3),(8,0),(9,3),(10,-2)])+' h f*\n'
run('lines-only',lines)

def tagged(pdf,pg):
    pg.StructParents=0;pdf.Root.StructTreeRoot=D(Type=N.StructTreeRoot,ParentTree=D(Nums=A()))
    pdf.Root.AcroForm=D(Fields=A());pg.Annots=A([D(Type=N.Annot,Subtype=N.Link,Rect=A([0,0,10,10]),A=D(S=N.URI,URI='https://example.test'))])
run('marked','/Span <</MCID 7>> BDC\n'+body+'EMC\n',tagged)
for name,gs in [('alpha',D(ca=.5)),('stroke-alpha',D(CA=.5)),('blend',D(BM=N.Multiply)),('almost-opaque',D(ca=p.Object.parse(b'0.99999999999999'))),('softmask',D(SMask=D(S=N.Alpha)))]:
    run(name,'/Unsafe gs\n'+body,lambda pdf,pg,gs=gs:setattr(pg,'Resources',D(ExtGState=D(Unsafe=gs))),False)
run('safe-gs','/Safe gs\n'+body,lambda pdf,pg:setattr(pg,'Resources',D(ExtGState=D(Safe=D(ca=1,CA=1,BM=N.Normal)))))
run('scope','q /Unsafe gs\n'+body+'Q\n'+body,lambda pdf,pg:setattr(pg,'Resources',D(ExtGState=D(Unsafe=D(ca=.5)))))
run('clip',body.replace('f*','W* n'),want=False)
run('stroke',body.replace('f*','B*'),want=False)
run('pattern','/Pattern cs\n'+body,want=False)
run('mixed-path',body.replace('f*','0 g f*'),want=False)
run('rectangle-prefix',body.replace(' m ',' m ',1).replace('f*','0 0 1 1 re f*'),want=False)
run('precision-reject',body.replace('.123456789','.1234567891'),want=False)
run('never-grow',outline(10.123456789,0)+'f*\n',want=False)
run('rollback', (outline(10.123456789,0)+'f*\n')*90, want=False)
run('text','BT\n'+body+'ET\n',want=False)
run('quality-control','0 0 m 1 1 l f\n',want=False)
run('knockout',extra=lambda pdf,pg:setattr(pg,'Group',D(S=N.Transparency,K=True)),want=False)
def shared(pdf,pg):
    pg2=pdf.add_blank_page();pg2.Contents=pg.Contents
run('shared',extra=shared,want=False)
run('content-array',extra=lambda pdf,pg:setattr(pg,'Contents',A([pg.Contents])),want=False)
(OUT/'tests.json').write_text(json.dumps(rows,indent=2));print(json.dumps(rows,indent=2))
