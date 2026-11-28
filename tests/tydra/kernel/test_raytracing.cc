// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cmath>
#include <iostream>
#include <vector>

#include "tydra/kernel/raytracing.hh"

using namespace lightusd::tydra::kernel;

static Triangle tri(float z, bool ds=false) {
  Triangle t; t.v0[0]=0; t.v0[1]=0; t.v0[2]=z; t.v1[0]=1; t.v1[1]=0; t.v1[2]=z; t.v2[0]=0; t.v2[1]=1; t.v2[2]=z; t.material_id=3; t.double_sided=ds; return t;
}

int main() {
  Ray r; r.origin[0]=0.2f; r.origin[1]=0.2f; r.origin[2]=-1; r.direction[0]=0; r.direction[1]=0; r.direction[2]=1;
  float t=0; assert(RayTriangle(r,tri(0,true),&t)); assert(std::fabs(t-1)<1e-6f);
  Ray miss=r; miss.origin[0]=2; float tm=0; assert(!RayTriangle(miss,tri(0),&tm));

  // backface: ray from +z looking -z
  Ray back; back.origin[2]=1; back.direction[2]=-1;
  assert(RayTriangle(back,tri(0,false),&t));
  assert(RayTriangle(back,tri(0,true),&t));

  Aabb box; box.empty=false; box.bmin[0]=0; box.bmin[1]=0; box.bmin[2]=-0.5f; box.bmax[0]=1; box.bmax[1]=1; box.bmax[2]=0.5f;
  float te=0,tx=0; assert(RayAabb(r,box,&te,&tx)); assert(te<0.5f+1e-5f && tx>0.5f-1e-5f);
  Ray away=r; away.direction[2]=-1; assert(!RayAabb(away,box,&te,&tx));

  // BVH parity on a grid of non-overlapping triangles
  std::vector<Triangle> tris;
  for(int y=0;y<4;++y) for(int x=0;x<4;++x){
    Triangle q=tri(0,true);
    for(int k=0;k<3;++k){ q.v0[k]+=float(x); q.v1[k]+=float(x); q.v2[k]+=float(x); }
    for(int k=0;k<3;++k){ q.v0[k]+=float(y)*0.0f; q.v1[k]+=float(y)*0.0f; q.v2[k]+=float(y)*0.0f; }
    tris.push_back(q);
  }
  Bvh bvh=BuildBvh(tris); assert(bvh.valid && !bvh.nodes.empty());
  std::vector<Ray> rays;
  for(int y=0;y<20;++y) for(int x=0;x<20;++x){ Ray q=r; q.origin[0]=x*0.05f; q.origin[1]=y*0.05f; rays.push_back(q); }
  size_t bad=0; assert(VerifyRayParity(tris,bvh,rays,1e-4f,&bad)); assert(bad==0);
  // direct hit
  Ray center=r; center.origin[0]=0.2f; center.origin[1]=0.2f; auto hb=RaycastBvh(tris,bvh,center); assert(hb.hit && std::fabs(hb.t-1)<1e-5f);
  // empty BVH is total
  Bvh empty=BuildBvh({}); assert(!empty.valid); assert(!RaycastBvh({},empty,r).hit);

  std::cout << "test_raytracing OK\n";
  return 0;
}
