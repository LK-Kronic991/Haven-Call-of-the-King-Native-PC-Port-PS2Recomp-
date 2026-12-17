import ctypes,sys
z=ctypes.CDLL('libzstd.so.1')
class Buf(ctypes.Structure): _fields_=[('ptr',ctypes.c_void_p),('size',ctypes.c_size_t),('pos',ctypes.c_size_t)]
z.ZSTD_createDStream.restype=ctypes.c_void_p
z.ZSTD_decompressStream.restype=ctypes.c_size_t
z.ZSTD_decompressStream.argtypes=[ctypes.c_void_p,ctypes.POINTER(Buf),ctypes.POINTER(Buf)]
z.ZSTD_isError.argtypes=[ctypes.c_size_t]
z.ZSTD_initDStream.argtypes=[ctypes.c_void_p]
data=open(sys.argv[1],'rb').read()
ds=z.ZSTD_createDStream(); z.ZSTD_initDStream(ds)
src=ctypes.create_string_buffer(data,len(data))
ib=Buf(ctypes.cast(src,ctypes.c_void_p),len(data),0)
out=bytearray(); N=1<<22; ob_mem=ctypes.create_string_buffer(N)
while ib.pos<ib.size:
    ob=Buf(ctypes.cast(ob_mem,ctypes.c_void_p),N,0)
    r=z.ZSTD_decompressStream(ds,ctypes.byref(ob),ctypes.byref(ib))
    if z.ZSTD_isError(r): raise SystemExit('err')
    out+=ob_mem.raw[:ob.pos]
open(sys.argv[2],'wb').write(out); print(len(out))
