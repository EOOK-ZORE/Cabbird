#pragma once
#include "runtime_helpers.hpp"
#include <cmath>
namespace special_dorm::skirt_motion {
// Exact damped spring for a held target: stable across render frame rates.
// Waist movement excites the motion; no artificial periodic force is added.
inline void Step(Vec3& position,Vec3& velocity,Vec3 goal,float dt,float stiffness=180.f,float damping=16.f){
 const float half=damping*.5f,omega=std::sqrt(stiffness-half*half);
 const float fade=std::exp(-half*dt),c=std::cos(omega*dt),s=std::sin(omega*dt)/omega;
 auto axis=[&](float& p,float& v,float g){float x=p-g,old=v;p=g+fade*(x*c+(old+half*x)*s);v=fade*(old*c-(half*old+stiffness*x)*s);};
 axis(position.x,velocity.x,goal.x);axis(position.y,velocity.y,goal.y);axis(position.z,velocity.z,goal.z);
}
inline void Limit(Vec3& position,Vec3& velocity,Vec3 goal,float distance){
 Vec3 d{position.x-goal.x,position.y-goal.y,position.z-goal.z};float length=std::sqrt(d.x*d.x+d.y*d.y+d.z*d.z);if(length<=distance)return;
 Vec3 n{d.x/length,d.y/length,d.z/length};position={goal.x+n.x*distance,goal.y+n.y*distance,goal.z+n.z*distance};
 float away=velocity.x*n.x+velocity.y*n.y+velocity.z*n.z;if(away>0){velocity.x-=away*n.x;velocity.y-=away*n.y;velocity.z-=away*n.z;}
}
}
