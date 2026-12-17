#include "runtime/gs/gs_types.h"
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
#include <cstdlib>
#include <map>
#include <cmath>
struct S { long n=0; double z0=1e30,z1=-1e30; float x0=1e9,x1=-1e9,y0=1e9,y1=-1e9,q0=1e30,q1=-1e30; int tme=0,type=0,fst=0; uint32_t fbp=0,zbp=0,test=0; uint64_t alpha=0; long order=0;};
int main(int argc,char**argv){
  FILE*f=fopen(argv[1],"rb"); int want=atoi(argv[2]);
  uint32_t h[8]; fread(h,4,8,f); fseek(f,32+h[2]+1024+8,SEEK_SET);
  std::vector<uint8_t> p; int frame=0; std::map<uint64_t,S> m; long idx=0;
  for(;;){ uint8_t k; uint32_t sz; if(fread(&k,1,1,f)!=1||fread(&sz,4,1,f)!=1)break; p.resize(sz); if(sz&&fread(p.data(),1,sz,f)!=sz)break;
    if(k==8){ if(++frame>want)break; continue;} if(frame!=want||k!=1)continue;
    GSPrimitiveBatch b; memcpy(&b,p.data(),sizeof b); ++idx;
    uint64_t key=((uint64_t)(b.state.prim.tme?b.state.context.tex0.tbp0:0xffff)<<32)|((uint64_t)b.state.prim.type<<24)|b.state.context.frame.fbp;
    S&s=m[key]; if(!s.n) s.order=idx; s.n++; s.tme=b.state.prim.tme; s.type=b.state.prim.type; s.fst=b.state.prim.fst; s.fbp=b.state.context.frame.fbp;
    for(int i=0;i<b.vertexCount;i++){auto&v=b.vertices[i]; s.z0=std::min(s.z0,v.z);s.z1=std::max(s.z1,v.z);s.x0=std::min(s.x0,v.x);s.x1=std::max(s.x1,v.x);s.y0=std::min(s.y0,v.y);s.y1=std::max(s.y1,v.y);s.q0=std::min(s.q0,v.q);s.q1=std::max(s.q1,v.q);}
  }
  std::vector<std::pair<long,uint64_t>> o; for(auto&kv:m)o.push_back({kv.second.order,kv.first}); std::sort(o.begin(),o.end());
  for(auto&e:o){auto&s=m[e.second]; printf("#%-6ld tex %5d type %d fst %d fbp %4u n %6ld  x %.0f..%.0f y %.0f..%.0f z %.0f..%.0f q %.3g..%.3g\n",s.order,(int)(e.second>>32)==0xffff?-1:(int)(e.second>>32),s.type,s.fst,s.fbp,s.n,s.x0,s.x1,s.y0,s.y1,s.z0,s.z1,s.q0,s.q1);}
}
