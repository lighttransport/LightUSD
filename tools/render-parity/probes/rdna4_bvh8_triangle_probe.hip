// RDNA4 (gfx12) image_bvh8_intersect_ray triangle-node probe.
// Encodes one uncompressed primitive node the way Mesa RADV does
// (src/amd/vulkan/bvh/encode.h radv_encode_triangle_gfx12, MIT) and checks
// t/u/v against a software Moller-Trumbore test on random rays.
// Build: hipcc --offload-arch=gfx1201 -O2 rdna4_bvh8_triangle_probe.hip
#include <hip/hip_runtime.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <vector>
#include <random>
typedef float v3f __attribute__((ext_vector_type(3)));
typedef unsigned v4u __attribute__((ext_vector_type(4)));
typedef unsigned v10u __attribute__((ext_vector_type(10)));

// Mesa bit_writer, host side
struct BW { uint32_t* d; uint32_t off=0,temp=0,count=0,total=0;
  void w(uint32_t data,uint32_t bits){ total+=bits;
    if(count+bits>=32){ temp|=data<<count; d[off++]=temp; bits-=32-count; data = count==0?0:(data>>(32-count)); temp=0;count=0; }
    temp|= bits? (data<<count):0; count+=bits; }
  void skip(uint32_t t){ if(t<=total+32){ w(0,t-total); return;} if(count>0){d[off]=temp;temp=0;} count=t%32; total=t; off=t/32; }
  void fin(){ if(count>0) d[off]=temp; } };
static void encodeTri(uint32_t* node,const float v[3][3],uint32_t triId){
  memset(node,0,128); BW b; b.d=node;
  const uint32_t mid = ((52+31)/32*32)/8 + 9*2*4 + 2*4;  // RADV_GFX12_UPDATABLE_..._MIDPOINT_OFFSET
  b.w(31,5);b.w(31,5);b.w(31,5);b.w(0,5);b.w(14,4);b.w(14,4);b.w(0,3);b.w(0,1);b.w(28,5);b.w(28,5);b.w(mid*8,10);
  for(int i=0;i<3;++i)for(int c=0;c<3;++c){uint32_t u;memcpy(&u,&v[i][c],4);b.w(u,32);}
  b.skip(mid*8-28); b.w(0,28); b.w(triId,28);
  b.skip(32*32-29);
  b.w(1,1);b.w(0,1);b.w(0,1);b.w(0,4);b.w(0,4);b.w(0,4);b.w(0,1);b.w(1,1);b.w(0,4);b.w(1,4);b.w(2,4);
  b.fin(); }

__global__ void k(const uint8_t* nodes,const float* rays,int n,unsigned* out){
  int i=blockIdx.x*blockDim.x+threadIdx.x; if(i>=n) return;
  const float* r=rays+i*6; v3f o={r[0],r[1],r[2]}, d={r[3],r[4],r[5]};
  const uint64_t bvhSize=1ull<<42;
  v4u desc; desc[0]=0; desc[1]=(1u<<20)|(1u<<31);
  desc[2]=(uint32_t)((bvhSize-1)&0xffffffffu);
  desc[3]=(uint32_t)((bvhSize-1)>>32)|(1u<<24)|(1u<<31)|(1u<<23)|(1u<<19)|(1u<<21)|(1u<<22);
  uint64_t node=((uint64_t)(uintptr_t)nodes)>>3;  // type 0 = triangle
  v3f ro,rd;
  v10u res=__builtin_amdgcn_image_bvh8_intersect_ray(node,1e30f,0xff,o,d,0,desc,&ro,&rd);
  for(int k2=0;k2<10;++k2) out[i*10+k2]=res[k2]; }

static bool mt(const float o[3],const float d[3],const float v[3][3],float*t,float*u,float*w){
  float e1[3],e2[3],p[3],q[3],s[3];for(int c=0;c<3;++c){e1[c]=v[1][c]-v[0][c];e2[c]=v[2][c]-v[0][c];s[c]=o[c]-v[0][c];}
  p[0]=d[1]*e2[2]-d[2]*e2[1];p[1]=d[2]*e2[0]-d[0]*e2[2];p[2]=d[0]*e2[1]-d[1]*e2[0];
  float det=e1[0]*p[0]+e1[1]*p[1]+e1[2]*p[2]; if(fabsf(det)<1e-12f) return false; float inv=1/det;
  *u=(s[0]*p[0]+s[1]*p[1]+s[2]*p[2])*inv; q[0]=s[1]*e1[2]-s[2]*e1[1];q[1]=s[2]*e1[0]-s[0]*e1[2];q[2]=s[0]*e1[1]-s[1]*e1[0];
  *w=(d[0]*q[0]+d[1]*q[1]+d[2]*q[2])*inv; *t=(e2[0]*q[0]+e2[1]*q[1]+e2[2]*q[2])*inv;
  return *u>=0&&*w>=0&&*u+*w<=1&&*t>0; }
int main(){
  const float v[3][3]={{-1,-1,2},{1.5f,-0.8f,2.3f},{0.2f,1.2f,1.8f}};
  uint32_t node[32]; encodeTri(node,v,1234);
  const int n=4096; std::vector<float> rays(n*6); std::mt19937 g(5); std::uniform_real_distribution<float> U(-1.3f,1.3f);
  for(int i=0;i<n;++i){float*r=&rays[i*6]; r[0]=U(g)*0.2f;r[1]=U(g)*0.2f;r[2]=0; float x=U(g),y=U(g),z=2; float l=sqrtf(x*x+y*y+z*z); r[3]=x/l;r[4]=y/l;r[5]=z/l;}
  uint8_t* dn; float* dr; unsigned* dout; hipMalloc(&dn,256); hipMalloc(&dr,n*24); hipMalloc(&dout,n*40);
  // 128-byte aligned
  hipMemcpy(dn,node,128,hipMemcpyHostToDevice); hipMemcpy(dr,rays.data(),n*24,hipMemcpyHostToDevice);
  hipLaunchKernelGGL(k,dim3((n+63)/64),dim3(64),0,0,dn,dr,n,dout); if(hipDeviceSynchronize()!=hipSuccess){printf("launch failed\n");return 1;}
  std::vector<unsigned> out(n*10); hipMemcpy(out.data(),dout,n*40,hipMemcpyDeviceToHost);
  int hitAgree=0,missAgree=0,disagree=0; double maxdt=0,maxdu=0,maxdv=0; int shown=0;
  for(int i=0;i<n;++i){ float t,u,w; bool h=mt(&rays[i*6],&rays[i*6+3],v,&t,&u,&w);
    float ht,hu,hv; memcpy(&ht,&out[i*10+0],4); unsigned uu=out[i*10+1]&0x7fffffff, vv=out[i*10+2]&0x7fffffff; memcpy(&hu,&uu,4);memcpy(&hv,&vv,4);
    bool hh = std::isfinite(ht) && ht<1e29f && ht>0;
    if(shown<3){printf("ray %d sw hit=%d t=%g u=%g v=%g | hw t=%g u=%g v=%g prim=%u nav=%u\n",i,h,h?t:0,h?u:0,h?w:0,ht,hu,hv,out[i*10+3]>>1,out[i*10+8]&3);shown++;}
    if(h&&hh){hitAgree++; maxdt=fmax(maxdt,fabs(t-ht)); maxdu=fmax(maxdu,fabs(u-hu)); maxdv=fmax(maxdv,fabs(w-hv));}
    else if(!h&&!hh) missAgree++; else disagree++; }
  printf("rays %d: both hit %d, both miss %d, disagree %d; max |dt| %.3g |du| %.3g |dv| %.3g\n",n,hitAgree,missAgree,disagree,maxdt,maxdu,maxdv);
}
