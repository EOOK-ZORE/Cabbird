#pragma once
#include "runtime_helpers.hpp"
#include <algorithm>
#include <cmath>
namespace special_dorm::tail_math {
inline Quat Normalize(Quat q){float n=std::sqrt(q.x*q.x+q.y*q.y+q.z*q.z+q.w*q.w);Require(n>1e-8f,"Tail rotation is singular");return {q.x/n,q.y/n,q.z/n,q.w/n};}
inline Quat Multiply(Quat a,Quat b){return {a.w*b.x+a.x*b.w+a.y*b.z-a.z*b.y,a.w*b.y-a.x*b.z+a.y*b.w+a.z*b.x,a.w*b.z+a.x*b.y-a.y*b.x+a.z*b.w,a.w*b.w-a.x*b.x-a.y*b.y-a.z*b.z};}
inline Quat Slerp(Quat a,Quat b,float t){
 a=Normalize(a);b=Normalize(b);float dot=a.x*b.x+a.y*b.y+a.z*b.z+a.w*b.w;
 if(dot<0){b={-b.x,-b.y,-b.z,-b.w};dot=-dot;}
 float x=1-t,y=t;
 if(dot<.9995f){float angle=std::acos(std::clamp(dot,-1.f,1.f)),s=std::sin(angle);x=std::sin((1-t)*angle)/s;y=std::sin(t*angle)/s;}
 return Normalize({a.x*x+b.x*y,a.y*x+b.y*y,a.z*x+b.z*y,a.w*x+b.w*y});
}
struct Sample{std::size_t lower{},upper{};float fraction{};};
inline std::vector<float> Arc(const std::vector<Vec3>& points){
 Require(points.size()>1,"Tail chain is incomplete");std::vector<float> arc(points.size());
 for(std::size_t i=1;i<points.size();++i){auto a=points[i],b=points[i-1];arc[i]=arc[i-1]+std::sqrt((a.x-b.x)*(a.x-b.x)+(a.y-b.y)*(a.y-b.y)+(a.z-b.z)*(a.z-b.z));}
 Require(arc.back()>1e-6f,"Tail chain has no length");float total=arc.back();for(auto& value:arc)value/=total;return arc;
}
inline Sample Locate(const std::vector<float>& arc,float position){
 position=std::clamp(position,0.f,1.f);auto upper=std::upper_bound(arc.begin(),arc.end(),position);
 if(upper==arc.end())return {arc.size()-1,arc.size()-1,0};
 auto i=static_cast<std::size_t>(upper-arc.begin());if(i==0)return {0,0,0};return {i-1,i,(position-arc[i-1])/(arc[i]-arc[i-1])};
}
}
