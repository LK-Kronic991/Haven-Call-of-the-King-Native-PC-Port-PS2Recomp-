"""Draws launcher.ico (a gold crown on dark blue). No game art."""
import struct, zlib
def img(n):
    S=4; W=n*S; px=[]
    pts=[(.16,.30),(.34,.52),(.50,.20),(.66,.52),(.84,.30),(.77,.70),(.23,.70)]
    def inside(x,y):
        r=False; j=len(pts)-1
        for i in range(len(pts)):
            (a,b),(c,d)=pts[i],pts[j]
            if (b>y)!=(d>y) and x<(c-a)*(y-b)/(d-b)+a: r=not r
            j=i
        return r or (.23<x<.77 and .74<y<.81)
    def col(x,y):
        q=.2; dx=max(q-x,x-1+q,0); dy=max(q-y,y-1+q,0)
        if dx*dx+dy*dy>q*q: return (0,0,0,0)
        return (226,168,76,255) if inside(x,y) else (int(34-16*y),int(42-20*y),int(70-32*y),255)
    raw=b''
    for y in range(n):
        raw+=b'\0'
        for x in range(n):
            c=[col((x+(i+.5)/S)/n,(y+(j+.5)/S)/n) for i in range(S) for j in range(S)]
            a=sum(k[3] for k in c)
            raw+=bytes([sum(k[i]*k[3] for k in c)//a if a else 0 for i in range(3)]+[a//len(c)])
    ch=lambda t,d: struct.pack('>I',len(d))+t+d+struct.pack('>I',zlib.crc32(t+d))
    return b'\x89PNG\r\n\x1a\n'+ch(b'IHDR',struct.pack('>IIBBBBB',n,n,8,6,0,0,0))+ch(b'IDAT',zlib.compress(raw,9))+ch(b'IEND',b'')
import os
sz=[16,24,32,48,64,256]; im=[img(n) for n in sz]; o=6+16*len(sz); h=struct.pack('<HHH',0,1,len(sz))
for n,d in zip(sz,im): h+=struct.pack('<BBBBHHII',n%256,n%256,0,0,1,32,len(d),o); o+=len(d)
open(os.path.join(os.path.dirname(os.path.abspath(__file__)),'launcher.ico'),'wb').write(h+b''.join(im))
