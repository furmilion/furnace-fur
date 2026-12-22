#!/usr/bin/env python3
# Renders charts from env_shape.csv / env_traj.csv (produced by env_shape):
#   chart_curves.png - normalized ramp curves + shape90 "type" diagram
#   chart_grid.png   - the clock x shift grid with settle times
# Pure python (zlib PNG), no matplotlib needed.
import zlib, struct, csv, math

# ---------------- tiny 4x6 font (rows top->bottom, bit3 = leftmost) ----------
FONT = {
 '0':[0x6,0x9,0x9,0x9,0x6], '1':[0x2,0x6,0x2,0x2,0x7], '2':[0xE,0x1,0x6,0x8,0xF],
 '3':[0xE,0x1,0x6,0x1,0xE], '4':[0x9,0x9,0xF,0x1,0x1], '5':[0xF,0x8,0xE,0x1,0xE],
 '6':[0x6,0x8,0xE,0x9,0x6], '7':[0xF,0x1,0x2,0x4,0x4], '8':[0x6,0x9,0x6,0x9,0x6],
 '9':[0x6,0x9,0x7,0x1,0x6],
 'A':[0x6,0x9,0xF,0x9,0x9], 'B':[0xE,0x9,0xE,0x9,0xE], 'C':[0x7,0x8,0x8,0x8,0x7],
 'D':[0xE,0x9,0x9,0x9,0xE], 'E':[0xF,0x8,0xE,0x8,0xF], 'F':[0xF,0x8,0xE,0x8,0x8],
 'G':[0x7,0x8,0xB,0x9,0x7], 'H':[0x9,0x9,0xF,0x9,0x9], 'I':[0x7,0x2,0x2,0x2,0x7],
 'J':[0x1,0x1,0x1,0x9,0x6], 'K':[0x9,0xA,0xC,0xA,0x9], 'L':[0x8,0x8,0x8,0x8,0xF],
 'M':[0x9,0xF,0xF,0x9,0x9], 'N':[0x9,0xD,0xF,0xB,0x9], 'O':[0x6,0x9,0x9,0x9,0x6],
 'P':[0xE,0x9,0xE,0x8,0x8], 'Q':[0x6,0x9,0x9,0xA,0x5], 'R':[0xE,0x9,0xE,0xA,0x9],
 'S':[0x7,0x8,0x6,0x1,0xE], 'T':[0xF,0x2,0x2,0x2,0x2], 'U':[0x9,0x9,0x9,0x9,0x6],
 'V':[0x9,0x9,0x9,0x6,0x6], 'W':[0x9,0x9,0xF,0xF,0x9], 'X':[0x0,0x9,0x6,0x9,0x0],
 'Y':[0x9,0x9,0x6,0x2,0x2], 'Z':[0xF,0x2,0x4,0x8,0xF],
 'x':[0x0,0x9,0x6,0x9,0x0], '.':[0x0,0x0,0x0,0x0,0x2], ',':[0x0,0x0,0x0,0x2,0x4],
 ':':[0x0,0x2,0x0,0x2,0x0], '-':[0x0,0x0,0xF,0x0,0x0], '/':[0x1,0x2,0x2,0x4,0x8],
 '%':[0x9,0x2,0x2,0x4,0x9], ' ':[0,0,0,0,0],
}

class Canvas:
    def __init__(self,w,h,bg=(255,255,255)):
        self.w=w; self.h=h; self.px=bytearray(bg*(w*h))
    def dot(self,x,y,c):
        if 0<=x<self.w and 0<=y<self.h:
            i=(y*self.w+x)*3; self.px[i:i+3]=bytes(c)
    def line(self,x0,y0,x1,y1,c):
        dx=abs(x1-x0); dy=-abs(y1-y0); sx=1 if x0<x1 else -1; sy=1 if y0<y1 else -1
        err=dx+dy
        while True:
            self.dot(x0,y0,c)
            if x0==x1 and y0==y1: break
            e2=2*err
            if e2>=dy: err+=dy; x0+=sx
            if e2<=dx: err+=dx; y0+=sy
    def rect(self,x0,y0,x1,y1,c,fill=False):
        if fill:
            for y in range(y0,y1+1):
                for x in range(x0,x1+1): self.dot(x,y,c)
        else:
            self.line(x0,y0,x1,y0,c); self.line(x1,y0,x1,y1,c)
            self.line(x1,y1,x0,y1,c); self.line(x0,y1,x0,y0,c)
    def text(self,x,y,s,c):
        s=s.upper()
        for ch in s:
            g=FONT.get(ch,FONT[' '])
            for ry,bits in enumerate(g):
                for rx in range(4):
                    if bits & (8>>rx): self.dot(x+rx,y+ry,c)
            x+=5
    def save(self,path):
        def chunk(tag,data):
            c=struct.pack('>I',len(data))+tag+data
            return c+struct.pack('>I',zlib.crc32(tag+data)&0xffffffff)
        raw=b''.join(b'\x00'+bytes(self.px[y*self.w*3:(y+1)*self.w*3]) for y in range(self.h))
        png=b'\x89PNG\r\n\x1a\n'+chunk(b'IHDR',struct.pack('>IIBBBBB',self.w,self.h,8,2,0,0,0))
        png+=chunk(b'IDAT',zlib.compress(raw,9))+chunk(b'IEND',b'')
        open(path,'wb').write(png)

def hue(h):  # 0..1 -> rgb
    i=int(h*6)%6; f=h*6-int(h*6)
    q=1.0-f
    t=f
    v=[(1,t,0),(q,1,0),(0,1,t),(0,q,1),(t,0,1),(1,0,q)][i]
    return tuple(int(28+200*x) for x in v)

def fmt_time(s):
    if s<0: return 'freeze'
    if s<0.002: return 'inst'
    if s<1.0: return '%dms'%(s*1000)
    if s<100.0: return '%.1fs'%s
    return '%.0fm'%(s/60)

HI={0:0xc0,1:0xd0,2:0xe0,3:0xf0,4:0xb0}  # clock index -> high nibble

# ---------------- load data -------------------------------------------------
rows=list(csv.DictReader(open('env_shape.csv')))
traj={}
for r in csv.DictReader(open('env_traj.csv')):
    traj.setdefault(r['rate'],[]).append((float(r['frac']),float(r['level'])))
shape={r['rate']:r for r in rows}

def get(r,k):
    v=shape[r][k]
    return float(v) if v not in ('',None) else -1.0

# ---------------- chart 1: curves + shape90 diagram -------------------------
W,H=1560,620
c=Canvas(W,H)
c.text(10,8,'Roland GP exponential branch (B0..FF): normalized ramps 0->255, t/t_settle',(40,40,40))

# left panel: curves colored by shift (nib)
PX0,PY0,PW,PH=60,40,680,520
c.rect(PX0,PY0,PX0+PW,PY0+PH,(120,120,120))
for x in range(5):
    c.line(PX0+x*PW//4,PY0,PX0+x*PW//4,PY0+PH,(225,225,225))
for y in range(5):
    c.line(PX0,PY0+y*PH//4,PX0+PW,PY0+y*PH//4,(225,225,225))
c.text(PX0+PW//2-60,PY0+PH+16,'t / t_settle',(40,40,40))
c.text(PX0-40,PY0-14,'level %  ->  100',(40,40,40))
for n in range(16):
    rate='%02X'%(0xb0+n)
    col=hue(n/16.0)
    for p in traj.get(rate,[]):
        pass
    pts=traj.get(rate,[])
    for i in range(len(pts)-1):
        x0=PX0+int(pts[i][0]*PW); y0=PY0+PH-int(pts[i][1]*PH)
        x1=PX0+int(pts[i+1][0]*PW); y1=PY0+PH-int(pts[i+1][1]*PH)
        c.line(x0,y0,x1,y1,col)
# legend: nib -> shift
for n in range(16):
    lx=PX0+PW+20; ly=PY0+16*(n%8)+2
    if n>=8: lx+=120
    c.line(lx,ly+4,lx+12,ly+4,hue(n/16.0))
    c.text(lx+18,ly,'n%02d sh%2d'%(n,(10-n)&15),(40,40,40))
c.text(PX0+PW+20,PY0+16*8+10,'color = low nibble (shift)',(40,40,40))
c.text(PX0+PW+20,PY0+16*8+22,'n0..n10: sh 10..0',(40,40,40))
c.text(PX0+PW+20,PY0+16*8+34,'n11..n15: sh 15..11',(40,40,40))

# right panel: shape90 diagram (x = nib, y = shape90) for all 5 clocks
QX0,QY0,QW,QH=920,40,560,520
c.rect(QX0,QY0,QX0+QW,QY0+QH,(120,120,120))
def y_of(v): return QY0+QH-int((v-0.25)/(0.60-0.25)*QH)
for v,g in ((0.301,'0.301 exp'),(0.556,'0.556 lin')):
    yy=y_of(v)
    c.line(QX0,yy,QX0+QW,yy,(220,80,80))
    c.text(QX0+QW-90,yy-12,g,(200,60,60))
for n in range(16):
    x=QX0+int((n+0.5)*QW/16)
    c.line(x,QY0+QH,x,QY0+QH+4,(0,0,0))
    c.text(x-6,QY0+QH+8,'%02d'%n,(40,40,40))
    for clk in range(5):
        rate='%02X'%(HI[clk]|n)
        s90=get(rate,'shape90')
        if s90<0: continue
        yy=y_of(s90)
        cc=[(200,60,60),(60,120,200),(60,170,90),(210,150,40),(150,80,190)][clk]
        c.rect(x-2,yy-2,x+2,yy+2,cc,True)
c.text(QX0+8,QY0-14,'shape90 = t50/t90  by low nibble (5 clocks per nib)',(40,40,40))
for clk in range(5):
    cc=[(200,60,60),(60,120,200),(60,170,90),(210,150,40),(150,80,190)][clk]
    c.line(QX0+QW-260+clk*52,QY0+22,QX0+QW-248+clk*52,QY0+22,cc)
    c.text(QX0+QW-244+clk*52,QY0+18,'BCDEF'[clk],(40,40,40))
c.text(QX0+8,QY0+QH-14,'up = more linear, down = more exponential',(120,120,120))
c.save('chart_curves.png')
print('chart_curves.png')

# ---------------- chart 2: the grid ----------------------------------------
GW,GH=1560,470
g=Canvas(GW,GH)
g.text(10,8,'Byte grid: rows = clock (write period), cols = low nibble -> shift; color = settle time',(40,40,40))
times=[]
for clk in range(5):
    for n in range(16):
        rate='%02X'%(HI[clk]|n)
        t=get(rate,'settle_s')
        if t>0: times.append(t)
lt=[math.log(t) for t in times]
lo,hi=min(lt),max(lt)
X0,Y0=110,60
CW,CH=86,72
names=['B every 1 frame','C every 4 frames','D every 16','E every 64','F every 128']
order=[4,0,1,2,3]  # display rows in letter order; clock index 4 = B (every frame)
for row in range(5):
    clk=order[row]
    g.text(10,Y0+row*CH+CH//2-6,names[row],(40,40,40))
    for n in range(16):
        rate='%02X'%(HI[clk]|n)
        t=get(rate,'settle_s')
        ok=shape[rate]['settle_iters'] not in ('-1','','-2')
        x0=X0+n*CW; y0=Y0+row*CH
        if ok:
            f=(math.log(t)-lo)/(hi-lo)
            col=(int(250-235*f),int(230-40*f),int(210+40*f))  # red(slow) -> blue(fast)... invert
            col=(int(30+40*f),int(60+150*(1-f)),int(230-190*f)) # blue(fast)->red(slow)
            g.rect(x0,y0,x0+CW-3,y0+CH-3,col,True)
            dark=sum(col)/3>140
            g.text(x0+6,y0+CH//2-12,fmt_time(t),(0,0,0) if dark else (255,255,255))
        g.rect(x0,y0,x0+CW-3,y0+CH-3,(90,90,90))
        g.text(x0+6,y0+4,'%02X'%(HI[clk]|n),(60,60,60) if ok and sum(col)/3>140 else (235,235,235))
for n in range(16):
    g.text(X0+n*CW+CW//2-18,Y0+5*CH+10,'n%02d sh%2d'%(n,(10-n)&15),(40,40,40))
g.text(10,Y0+5*CH+34,'shift = (10-nib) mod 16:  n0..n10 = sh10..0 (fast ladder),  n11..n15 = sh15..11 (slow wrap)',(40,40,40))
g.text(10,Y0+5*CH+48,'DURATION = F(SHIFT) X WRITE PERIOD;  ROWS DIFFER EXACTLY BY 1:4:16:64:128',(40,40,40))
g.save('chart_grid.png')
print('chart_grid.png')
