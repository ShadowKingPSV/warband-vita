#!/usr/bin/env python3
"""LiveArea manual pages (sce_sys/manual) for the Warband port.

Usage: python3 -I make_manual.py <game dir> <vglyph dir> <out dir>

<game dir> holds main/Textures (bg2.dds, warrider_logo.dds, font.dds) and
patch/Data/font_data.xml from the user's own game files. <vglyph dir> is the
output of make_vglyph.py (gamepad_layout.dds, gamepad_layout_tr.dds). Page
texts are extras/manual/en.json and tr.json: English pages first, then
Turkish (the Vita has no Turkish system language). Writes 960x544 8-bit
PNGs 001.png, 002.png, ...
"""
import re, sys, json, os
from PIL import Image
root=os.path.join(sys.argv[1],''); vglyph=sys.argv[2]; out=sys.argv[3]
here=os.path.dirname(os.path.abspath(__file__))
os.makedirs(out, exist_ok=True)
def save8(im, path):
    im.convert('RGB').quantize(256,method=Image.Quantize.MEDIANCUT,dither=Image.Dither.FLOYDSTEINBERG).save(path,optimize=True)
def make_bg():
    src=Image.open(root+'main/Textures/bg2.dds').convert('RGB').crop((0,0,1024,766))
    W,H=960,544; B=40
    out=Image.new('RGB',(W,H))
    sw,sh=src.size
    def p(box,dst):
        out.paste(src.crop(box).resize((dst[2]-dst[0],dst[3]-dst[1]),Image.LANCZOS),(dst[0],dst[1]))
    p((0,0,B,B),(0,0,B,B)); p((sw-B,0,sw,B),(W-B,0,W,B)); p((0,sh-B,B,sh),(0,H-B,B,H)); p((sw-B,sh-B,sw,sh),(W-B,H-B,W,H))
    p((B,0,sw-B,B),(B,0,W-B,B)); p((B,sh-B,sw-B,sh),(B,H-B,W-B,H))
    p((0,B,B,sh-B),(0,B,B,H-B)); p((sw-B,B,sw,sh-B),(W-B,B,W,H-B))
    inner=src.crop((B,B,sw-B,sh-B)).resize((W-2*B,H-2*B),Image.LANCZOS)
    # flatten the top-to-bottom darkening
    px=inner.load(); iw,ih=inner.size
    rows=[sum(sum(px[x,y]) for x in range(0,iw,16))/(3*len(range(0,iw,16))) for y in range(ih)]
    tgt=max(rows)*0.97
    for y in range(ih):
        f=min(1.8,tgt/max(rows[y],1))
        for x in range(iw):
            r,g,b=px[x,y]; px[x,y]=(min(255,int(r*f)),min(255,int(g*f)),min(255,int(b*f)))
    lt=Image.new('RGB',inner.size,(236,214,168))
    mask=Image.linear_gradient('L').resize(inner.size).point(lambda v:int(40+v*0.45))
    inner=Image.composite(lt,inner,mask)
    out.paste(inner,(B,B))
    PAGE_BG=out
    return out
font=Image.open(root+'main/Textures/font.dds').convert('RGBA')
g={}
for m in re.finditer(r'<character ([^/]*)/>', open(root+'patch/Data/font_data.xml',encoding='utf-8').read()):
    d=dict(re.findall(r'(\w+)="(-?\d+)"', m.group(1))); g[int(d['code'])]={k:int(v) for k,v in d.items()}
BASE=70
def width(t): return sum(g[ord(c)]['postshift'] for c in t)
def render(text, color, scale):
    x=0; parts=[]
    for ch in text:
        c=g[ord(ch)]
        if 'u' in c: parts.append((x+c['preshift'],BASE-c['yadjust'],font.crop((c['u'],c['v'],c['w'],c['h']))))
        x+=c['postshift']
    img=Image.new('RGBA',(x+20,120),(0,0,0,0))
    for px,py,gl in parts:
        col=Image.new('RGBA',gl.size,color); col.putalpha(gl.split()[3]); img.alpha_composite(col,(px,py+10))
    s=img.resize((max(1,int(img.width*scale)),int(120*scale)),Image.LANCZOS)
    return s
def wrap(text, maxw, scale):
    out=[]; cur=''
    for w in text.split(' '):
        t=(cur+' '+w).strip()
        if width(t)*scale>maxw and cur: out.append(cur); cur=w
        else: cur=t
    out.append(cur); return out
INK=(52,32,14,255); RED=(120,30,18,255); GREY=(95,70,45,255)
def special(spec, base):
    if spec.get('kind')=='cover':
        logo=Image.open(root+'main/Textures/warrider_logo.dds').convert('RGBA'); logo=logo.crop(logo.getbbox())
        logo=logo.resize((620,int(logo.height*620/logo.width)),Image.LANCZOS); base.alpha_composite(logo,((960-620)//2,45))
        y=45+logo.height+4
        t=render(spec['sub'],RED,0.55); base.alpha_composite(t,((960-t.width)//2,y)); y+=70
        for ln in spec['lines']:
            t=render(ln,INK,0.30); base.alpha_composite(t,((960-t.width)//2,y)); y+=28
        return True
    if spec.get('kind')=='layout':
        lay=Image.open(os.path.join(vglyph,spec['img'])).convert('RGBA'); lay=lay.crop((0,130,512,416))
        lay=lay.resize((int(lay.width*1.25),int(lay.height*1.25)),Image.LANCZOS)
        t=render(spec['title'],RED,0.62); base.alpha_composite(t,(70,44-6))
        base.alpha_composite(lay,((960-lay.width)//2,100))
        if 'note' in spec:
            n=render(spec['note'],INK,0.26); base.alpha_composite(n,((960-n.width)//2,544-68))
        return True
    return False
def page(spec, outp):
    base=PAGE_BG.copy().convert('RGBA')
    if special(spec, base):
        if 'sign' in spec: f=render(spec['sign'],GREY,0.30); base.alpha_composite(f,(890-f.width,544-82))
        save8(base,outp); return
    L,R=70,890; y=44
    t=render(spec['title'],RED,0.62); base.alpha_composite(t,(L,y-int(10*0.62))); y+=int(120*0.62)-8
    # rule under title
    for x in range(L,R):
        a=base.getpixel((x,y)); base.putpixel((x,y),(int(a[0]*0.55),int(a[1]*0.55),int(a[2]*0.55),255))
    y+=12
    S=spec.get('scale',0.30); lh=int(120*S*0.74)
    colw=spec.get('col',230)
    for row in spec['rows']:
        if isinstance(row,str):
            if row.startswith('#'):
                y+=6; h=render(row[1:],RED,S*1.12); base.alpha_composite(h,(L,y-int(10*S))); y+=int(lh*1.15); continue
            for ln in wrap(row,R-L,S):
                base.alpha_composite(render(ln,INK,S),(L,y-int(10*S))); y+=lh
            y+=4; continue
        k,v=row
        kl=wrap(k,colw-14,S); vl=wrap(v,R-L-colw,S)
        for i,ln in enumerate(kl): base.alpha_composite(render(ln,RED if spec.get('redkeys',True) else INK,S),(L,y+i*lh-int(10*S)))
        for i,ln in enumerate(vl): base.alpha_composite(render(ln,INK,S),(L+colw,y+i*lh-int(10*S)))
        y+=max(len(kl),len(vl))*lh+3
    if 'foot' in spec:
        f=render(spec['foot'],GREY,0.22); base.alpha_composite(f,(R-f.width+10,62))
    if y>544-50: print('OVERFLOW',outp,y)
    if 'sign' in spec: f=render(spec['sign'],GREY,0.30); base.alpha_composite(f,(890-f.width,544-82))
    save8(base,outp)
PAGE_BG=make_bg()
n=0
for lang in ('en','tr'):
    for sp in json.load(open(os.path.join(here,'..','manual',lang+'.json'),encoding='utf-8')):
        n+=1; page(sp, os.path.join(out,'%03d.png'%n))
print('pages:',n)
