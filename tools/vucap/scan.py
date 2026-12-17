import struct,sys,collections
f=open(sys.argv[1],'rb')
h=struct.unpack('<4I',f.read(16)); ssz=h[2]
print('header',hex(h[0]),'statesize',ssz)
progs=collections.Counter(); runs=0; codes={}
pcs=collections.Counter()
while True:
    hd=f.read(16)
    if len(hd)<16: break
    tag,csz,dsz,newc=struct.unpack('<4I',hd)
    hsh=struct.unpack('<Q',f.read(8))[0]
    st=f.read(ssz)
    pc=struct.unpack_from('<I',st,32*16+16*4+4*4+4*4)[0]
    if newc: codes[hsh]=f.read(csz)
    f.seek(dsz,1)
    runs+=1; progs[hsh]+=1; pcs[(hsh,pc)]+=1
print('runs',runs,'distinct code images',len(codes))
for (hsh,pc),n in pcs.most_common(40): print(hex(hsh)[-8:],hex(pc),n)
