#pragma once

#include "runtime_helpers.hpp"
#include "outfit_profiles.hpp"
#include "tail_math.hpp"
#include "skirt_motion.hpp"
#include "cabbird/sdk/services/unity_method_hook.h"
#include <array>
#include <cmath>
#include <functional>
#include <chrono>

namespace special_dorm {
// A world actor remains the animation/gameplay owner. A separate, engine-created IModel
// supplies the dorm body and garments. Only its display transforms are written here.
struct Matrix {
    float v[16]{}; // Unity Matrix4x4 column order.
    float& At(int row, int col) { return v[col * 4 + row]; }
    float At(int row, int col) const { return v[col * 4 + row]; }
    static Matrix Identity() { Matrix m; for (int i=0;i<4;++i) m.At(i,i)=1; return m; }
};
inline Matrix Multiply(const Matrix& a, const Matrix& b) {
    Matrix result;
    for (int row=0;row<4;++row) for (int col=0;col<4;++col)
        for (int k=0;k<4;++k) result.At(row,col)+=a.At(row,k)*b.At(k,col);
    return result;
}
inline Matrix Inverse(const Matrix& input) {
    double a[4][8]{};
    for(int row=0;row<4;++row) for(int col=0;col<4;++col) { a[row][col]=input.At(row,col);a[row][col+4]=row==col; }
    for(int col=0;col<4;++col) {
        int pivot=col;
        for(int row=col+1;row<4;++row) if(std::abs(a[row][col])>std::abs(a[pivot][col])) pivot=row;
        Require(std::abs(a[pivot][col])>1e-9,"A model reference transform is singular");
        for(int k=0;k<8;++k) std::swap(a[col][k],a[pivot][k]);
        const double divisor=a[col][col]; for(int k=0;k<8;++k) a[col][k]/=divisor;
        for(int row=0;row<4;++row) if(row!=col) {
            const double factor=a[row][col];for(int k=0;k<8;++k) a[row][k]-=factor*a[col][k];
        }
    }
    Matrix result;for(int row=0;row<4;++row) for(int col=0;col<4;++col) result.At(row,col)=static_cast<float>(a[row][col+4]);
    return result;
}
// Extract an orthonormal rotation from Unity's column-major affine matrix.
// Positive nonuniform scale and small blend-induced shear are removed in C++.
inline Quat MatrixRotation(const Matrix& m) {
    auto normalize=[](Vec3 v){float n=std::sqrt(v.x*v.x+v.y*v.y+v.z*v.z);Require(n>1e-8f,"Rotation basis is singular");return Vec3{v.x/n,v.y/n,v.z/n};};
    Vec3 x=normalize({m.At(0,0),m.At(1,0),m.At(2,0)}),y{m.At(0,1),m.At(1,1),m.At(2,1)};
    const float projection=x.x*y.x+x.y*y.y+x.z*y.z;y=normalize({y.x-x.x*projection,y.y-x.y*projection,y.z-x.z*projection});
    Vec3 z{x.y*y.z-x.z*y.y,x.z*y.x-x.x*y.z,x.x*y.y-x.y*y.x};
    float a[3][3]{{x.x,y.x,z.x},{x.y,y.y,z.y},{x.z,y.z,z.z}};Quat q;float trace=a[0][0]+a[1][1]+a[2][2];
    if(trace>0){float t=2*std::sqrt(trace+1);q={(a[2][1]-a[1][2])/t,(a[0][2]-a[2][0])/t,(a[1][0]-a[0][1])/t,t*.25f};}
    else {int i=a[1][1]>a[0][0]?1:0;if(a[2][2]>a[i][i])i=2;int j=(i+1)%3,k=(i+2)%3;float t=2*std::sqrt(std::max(0.f,1+a[i][i]-a[j][j]-a[k][k]));Require(t>1e-8f,"Rotation basis is invalid");float v[3]{};v[i]=t*.25f;v[j]=(a[i][j]+a[j][i])/t;v[k]=(a[i][k]+a[k][i])/t;q={v[0],v[1],v[2],(a[k][j]-a[j][k])/t};}
    return tail_math::Normalize(q);
}
// SDK player identity is the managed Entity.data address, not BiologyAvatar's
// gameplay int32 entityId. Keep the two namespaces separate.
struct RetargetSpec { int slot{}, hero{}, unit{}; Object* source{}; std::string sourcePath, targetPath; std::uint64_t sourceIdentity{}; };
inline bool ShouldDisplay(int slot,bool sourceActive,std::uint64_t sourceIdentity,std::uint64_t controlledIdentity){
    return sourceActive&&(slot<0||(controlledIdentity!=0&&sourceIdentity==controlledIdentity));
}
namespace garment_math {
inline Vec3 Add(Vec3 a,Vec3 b){return {a.x+b.x,a.y+b.y,a.z+b.z};}
inline Vec3 Sub(Vec3 a,Vec3 b){return {a.x-b.x,a.y-b.y,a.z-b.z};}
inline Vec3 Scale(Vec3 a,float t){return {a.x*t,a.y*t,a.z*t};}
inline float Dot(Vec3 a,Vec3 b){return a.x*b.x+a.y*b.y+a.z*b.z;}
inline Vec3 Point(const Matrix& m,Vec3 p,float w=1){return {m.At(0,0)*p.x+m.At(0,1)*p.y+m.At(0,2)*p.z+m.At(0,3)*w,m.At(1,0)*p.x+m.At(1,1)*p.y+m.At(1,2)*p.z+m.At(1,3)*w,m.At(2,0)*p.x+m.At(2,1)*p.y+m.At(2,2)*p.z+m.At(2,3)*w};}
inline Vec3 Normal(Vec3 a){float n=std::sqrt(Dot(a,a));return n>1e-8f?Scale(a,1/n):Vec3{};}
inline Vec3 Cross(Vec3 a,Vec3 b){return {a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x};}
inline Vec3 BoundedPush(Vec3 push,float& remaining){float length=std::sqrt(Dot(push,push));if(length<1e-8f||remaining<=0)return {};float used=std::min(length,remaining);remaining-=used;return Scale(push,used/length);}
inline Quat Conjugate(Quat q){return {-q.x,-q.y,-q.z,q.w};}
inline void RotateBasis(Matrix& m,Quat q){q=tail_math::Normalize(q);Matrix r=Matrix::Identity();float x=q.x,y=q.y,z=q.z,w=q.w;
 r.At(0,0)=1-2*(y*y+z*z);r.At(0,1)=2*(x*y-z*w);r.At(0,2)=2*(x*z+y*w);r.At(1,0)=2*(x*y+z*w);r.At(1,1)=1-2*(x*x+z*z);r.At(1,2)=2*(y*z-x*w);r.At(2,0)=2*(x*z-y*w);r.At(2,1)=2*(y*z+x*w);r.At(2,2)=1-2*(x*x+y*y);
 auto result=Multiply(r,m);for(int i=0;i<3;++i)for(int j=0;j<3;++j)m.At(i,j)=result.At(i,j);
}
inline Vec3 Closest(Vec3 p,Vec3 a,Vec3 b,Vec3 c){
    auto ab=Sub(b,a),ac=Sub(c,a),ap=Sub(p,a);float d1=Dot(ab,ap),d2=Dot(ac,ap);
    if(d1<=0&&d2<=0)return a;
    auto bp=Sub(p,b);float d3=Dot(ab,bp),d4=Dot(ac,bp);if(d3>=0&&d4<=d3)return b;
    float vc=d1*d4-d3*d2;if(vc<=0&&d1>=0&&d3<=0)return Add(a,Scale(ab,d1/(d1-d3)));
    auto cp=Sub(p,c);float d5=Dot(ab,cp),d6=Dot(ac,cp);if(d6>=0&&d5<=d6)return c;
    float vb=d5*d2-d1*d6;if(vb<=0&&d2>=0&&d6<=0)return Add(a,Scale(ac,d2/(d2-d6)));
    float va=d3*d6-d5*d4;if(va<=0&&(d4-d3)>=0&&(d5-d6)>=0)return Add(b,Scale(Sub(c,b),(d4-d3)/((d4-d3)+(d5-d6))));
    float sum=va+vb+vc;if(std::abs(sum)<1e-12f)return a;
    return Add(a,Add(Scale(ab,vb/sum),Scale(ac,vc/sum)));
}
inline float ClearanceCorrection(float distance,float clearance,float scale,bool preserveRestGap){
    if(distance<clearance)return clearance-distance;
    return preserveRestGap?std::min(clearance+.002f*scale-distance,0.f):0.f;
}
inline float BoundsFloor(const Matrix& transform,Vec3 center,Vec3 extents){
    return Point(transform,center).y-std::abs(transform.At(1,0))*extents.x-std::abs(transform.At(1,1))*extents.y-std::abs(transform.At(1,2))*extents.z;
}
inline Vec3 SurfaceCorrection(Vec3 p,Vec3 a,Vec3 b,Vec3 c,Vec3 guide,float margin){
    auto face=Normal(Cross(Sub(b,a),Sub(c,a)));if(Dot(face,guide)<0)face=Scale(face,-1);
    auto outward=Normal(Add(Normal(guide),face));auto q=Closest(p,a,b,c);
    return Scale(outward,std::clamp(margin-Dot(Sub(p,q),outward),0.f,.015f));
}
}

class DisplayRetarget {
    using Ref=ManagedRef;
    struct Bone { Ref source,target; Matrix restCorrection; std::size_t depth{}; };
    struct Anchor {Ref source;Matrix inverseRest;};
    struct TailSource {Ref bone;Matrix inverseRest;};
    struct TailTarget {Ref bone;Vec3 localPosition,localScale;Quat restRotation;tail_math::Sample sample;};
    struct Capsule {Ref start,end;float radius;bool arm{};};
    struct SurfaceVertex{Vec3 position,normal;std::vector<std::pair<std::size_t,float>> weights;};
    struct Garment {
        Ref target;Matrix rest;std::vector<std::pair<std::size_t,float>> weights;
        Vec3 scale,position{},velocity{};bool skirt{},sleeve{},initialized{};std::size_t depth{},waistAnchor{};
        float stiffness{180},damping{16},maxOffset{.05f},waistFollow{.6f};
        Vec3 lastLocalPosition;Quat lastLocalRotation;bool externalReady{},externalMotion{true};
        Vec3 proxyLocal;std::vector<Vec3> contactProxies;std::vector<std::array<SurfaceVertex,3>> surfaces;float margin{};bool frontPanel{},preserveRestGap{},stocking{};
    };
    struct Hidden { Ref renderer,token; };
    struct RigWatch {int hash{};Ref bone;};
    struct Face {
        Ref source,target,sourceMesh,targetMesh;
        std::vector<std::pair<int,int>> indices;

    };
    struct Volume {Vec3 a,b;float radius;bool arm;};
    struct Actor {
        RetargetSpec spec;
        Ref source,targetPool,cancellation,nullableToken,task,model,avatar,root;
        std::vector<Bone> bones;
        std::vector<Anchor> anchors;
        std::vector<TailSource> tailSources;std::vector<TailTarget> tailTargets;
        std::vector<Garment> garments;
        std::vector<Capsule> capsules;
        std::vector<Matrix> anchorScratch;std::vector<Quat> tailScratch;std::vector<Volume> volumeScratch;
        std::vector<std::pair<Object*,Matrix>> boneScratch,garmentScratch;
        std::chrono::steady_clock::time_point lastPose{};
        std::vector<Hidden> hidden;
        std::vector<Ref> stocking;
        std::vector<Face> faces;
        Ref animator,sourceRig,sourceRigRoot,sourceHips,sourceParent,sourceRenderer,sourceMesh;int sourceLayer{};std::vector<RigWatch> sourceWatches;bool rebindRequired{};
        int oldCulling{};
        bool cullingChanged{},ready{},failed{},visible{},visibilityKnown{};
        std::string pending{"prefab asset"};
        std::chrono::steady_clock::time_point started{std::chrono::steady_clock::now()};
    };
    struct BoneInfo {Object* transform{};std::string path;Matrix modelRest;};
    std::map<int,Actor> actors_;
    bool refreshSources_{};std::uint64_t lastControlled_{};
    const CabbirdUnityMethodHookServiceV1* hooks_{};
    const CabbirdIl2CppServiceV2* il2cpp_{};
    CabbirdUnityMethodHookInfoV1 hook_{sizeof(hook_)};
    const CabbirdMethodInfoV1* method_{};
    cabbird::plugins::native::Cache metadata_;
    inline static std::atomic<DisplayRetarget*> active_{};
    inline static std::uintptr_t original_{};
    static constexpr auto kPool="Lens.Gameplay.Modules.BigWorld.ModelManager.Pool";
    static constexpr auto kModel="Lens.Gameplay.Modules.BigWorld.IModel";
    static constexpr auto kAvatar="Lens.Gameplay.Managers.CostumeChangeManager.BiologyAvatar";

    static Object* Transform(Runtime& r,Object* object) {return Invoke(r,object,"get_transform","UnityEngine.Transform");}
    static Matrix World(Runtime& r,Object* transform) {return r.Value<Matrix>(Invoke(r,transform,"get_localToWorldMatrix","UnityEngine.Matrix4x4"),"UnityEngine.Matrix4x4");}
    static std::string Name(Runtime& r,Object* object) {return r.View().ReadString(Invoke(r,object,"get_name","System.String")).value_or("");}
    static Object* Avatar(Runtime& r,Object* go) {
        bool inactive=true;
        auto* list=Invoke(r,go,"GetComponentsInChildren","UnityEngine.Component[]",{"System.Type","System.Boolean"},{r.SystemType(kAvatar),&inactive});
        auto entries=r.Items(list,16);
        Require(entries.size()==1,"The display prefab must contain exactly one BiologyAvatar");
        return entries.front();
    }
    static std::map<std::string,BoneInfo> Capture(Runtime& r,Object* go,bool live,Object* knownAvatar=nullptr) {
        auto* root=Transform(r,go); const auto inverse=Inverse(World(r,root));
        Object* list{};
        if(live) {
            auto* avatar=knownAvatar?knownAvatar:Avatar(r,go);
            auto* data=Invoke(r,avatar,"get_bone","Lens.Gameplay.Managers.CostumeChangeManager.BoneSerializeData");
            list=r.NewGeneric("System.Collections.Generic.List`1",{"UnityEngine.Transform"});
            Invoke(r,data,"GetAllBonesNoAlloc","System.Void",{"System.Collections.Generic.List<UnityEngine.Transform>"},{list});
        } else {
            bool inactive=true;
            list=Invoke(r,go,"GetComponentsInChildren","UnityEngine.Component[]",{"System.Type","System.Boolean"},{r.SystemType("UnityEngine.Transform"),&inactive});
        }
        std::map<std::string,BoneInfo> result;std::set<std::string> ambiguous;
        for(auto* t:r.Items(list,2048)) {
            if(!Alive(r,t) || t==root)continue;
            const auto name=Name(r,t);std::string path=name;
            auto* parent=Invoke(r,t,"get_parent","UnityEngine.Transform");
            for(int depth=0;parent && parent!=root && depth<64;++depth) {
                path=Name(r,parent)+"/"+path;parent=Invoke(r,parent,"get_parent","UnityEngine.Transform");
            }
            if(!result.emplace(name,BoneInfo{t,std::move(path),Multiply(inverse,World(r,t))}).second)ambiguous.insert(name);
        }
        for(const auto& name:ambiguous)result.erase(name);
        return result;
    }
    static bool SourceRigMatches(Runtime& r,const Actor& actor){
        auto* sourceTransform=Transform(r,actor.source.Get(r));
        if(Invoke(r,sourceTransform,"get_parent","UnityEngine.Transform")!=actor.sourceParent.Get(r))return false;
        auto* sourceGo=Invoke(r,actor.source.Get(r),"get_gameObject","UnityEngine.GameObject");
        if(actor.sourceRenderer){auto* renderer=actor.sourceRenderer.Get(r);if(!Alive(r,renderer)||Invoke(r,renderer,"get_sharedMesh","UnityEngine.Mesh")!=actor.sourceMesh.Get(r))return false;sourceGo=Invoke(r,renderer,"get_gameObject","UnityEngine.GameObject");}
        if(r.Value<int>(Invoke(r,sourceGo,"get_layer","System.Int32"))!=actor.sourceLayer)return false;
        auto* rig=Invoke(r,actor.source.Get(r),"get_bone","Lens.Gameplay.Managers.CostumeChangeManager.BoneSerializeData");
        if(rig!=actor.sourceRig.Get(r))return false;
        if(Invoke(r,rig,"get_globalRoot","UnityEngine.Transform")!=actor.sourceRigRoot.Get(r)||Invoke(r,rig,"get_hipsRoot","UnityEngine.Transform")!=actor.sourceHips.Get(r))return false;
        for(const auto& watch:actor.sourceWatches){int hash=watch.hash;if(Invoke(r,rig,"GetBone","UnityEngine.Transform",{"System.Int32"},{&hash})!=watch.bone.Get(r))return false;}
        return true;
    }
    static void DisableAnimators(Runtime& r,Object* go) {
        bool inactive=true,enabled=false;
        for(const auto* type:{"UnityEngine.Animator","Lens.Gameplay.Modules.BigWorld.PlayableAnimator.PlayableAnimator"}) {
            auto* list=Invoke(r,go,"GetComponentsInChildren","UnityEngine.Component[]",{"System.Type","System.Boolean"},{r.SystemType(type),&inactive});
            for(auto* component:r.Items(list,16))Invoke(r,component,"set_enabled","System.Void",{"System.Boolean"},{&enabled});
        }
    }
    static std::map<std::string,Matrix> BindReferences(Runtime& r,Object* avatar,Object* go) {
        const auto inverseRoot=Inverse(World(r,Transform(r,go)));
        std::map<std::string,Matrix> result;
        for(auto* renderer:r.Items(Invoke(r,avatar,"get_allRenderers","System.Collections.Generic.IEnumerable<UnityEngine.SkinnedMeshRenderer>"),128)) {
            auto* mesh=Invoke(r,renderer,"get_sharedMesh","UnityEngine.Mesh");
            if(!Alive(r,mesh))continue;
            const auto bones=r.Items(Invoke(r,renderer,"get_bones","UnityEngine.Transform[]"),2048);
            const auto matrices=r.Items(Invoke(r,mesh,"get_bindposes","UnityEngine.Matrix4x4[]"),2048);
            Require(bones.size()==matrices.size(),"Skin bone and bind-pose counts differ");
            const auto rendererModel=Multiply(inverseRoot,World(r,Transform(r,renderer)));
            for(std::size_t i=0;i<bones.size();++i)if(Alive(r,bones[i]))
                result.try_emplace(Name(r,bones[i]),Multiply(rendererModel,Inverse(r.Value<Matrix>(matrices[i],"UnityEngine.Matrix4x4"))));
        }
        return result;
    }
    static std::optional<float> SoleHeight(Runtime& r,Object* avatar,Object* go,const std::string& rendererName){
        const auto inverseRoot=Inverse(World(r,Transform(r,go)));
        for(auto* renderer:r.Items(Invoke(r,avatar,"get_allRenderers","System.Collections.Generic.IEnumerable<UnityEngine.SkinnedMeshRenderer>"),128)){
            if(Name(r,renderer)!=rendererName)continue;
            auto* mesh=Invoke(r,renderer,"get_sharedMesh","UnityEngine.Mesh");if(!Alive(r,mesh))continue;
            struct Bounds{Vec3 center,extents;};
            auto bounds=r.Value<Bounds>(Invoke(r,mesh,"get_bounds","UnityEngine.Bounds"),"UnityEngine.Bounds");
            auto transform=Multiply(inverseRoot,World(r,Transform(r,renderer)));
            return garment_math::BoundsFloor(transform,bounds.center,bounds.extents);
        }
        return std::nullopt;
    }
    static Object* NullableToken(Runtime& r,Object* cancellation,const CabbirdMethodInfoV1* initialize) {
        auto* token=Invoke(r,cancellation,"get_Token","System.Threading.CancellationToken");
        auto* cls=r.Api().il2cpp_class_from_type(r.Api().v1.il2cpp_method_get_param(initialize,1));
        auto* result=r.New(cls,false);
        r.Invoke(r.Method(cls,".ctor","System.Void",{"System.Threading.CancellationToken"}),result,
            {r.Api().v1.il2cpp_object_unbox(token)});
        return result;
    }
    static Object* Pool(Runtime& r,const std::string& path,Object* token,Actor& actor) {
        auto* manager=r.Invoke(r.Method("Lens.Gameplay.Modules.BigWorld.ModelManager","get_Instance",
            "Lens.Gameplay.Modules.BigWorld.ModelManager",{},true));
        auto* pool=r.New(kPool);actor.targetPool=Ref(r,pool);
        r.SetRef(pool,r.Field(kPool,"path","System.String"),r.String(path));
        r.SetRef(pool,r.Field(kPool,"loadHandler","@ref"),r.Ref(manager,"loadHandler"));
        int priority{};
        r.Invoke(r.Method(kPool,"Initialize","System.Void",{"System.Action","System.Nullable<System.Threading.CancellationToken>","@enum32"}),
            pool,{nullptr,r.Api().v1.il2cpp_object_unbox(token),&priority});
        return pool;
    }
    static bool PartsReady(Runtime& r,Object* avatar,std::string& pending) {
        const auto parts=r.Items(Invoke(r,avatar,"GetListPart","System.Collections.Generic.List<Lens.Gameplay.Managers.CostumeChangeManager.AvatarPart>"),32);
        std::size_t loaded{};
        for(auto* part:parts)if(r.Value<bool>(Invoke(r,part,"get_isLoaded","System.Boolean")) &&
            !r.Value<bool>(Invoke(r,part,"get_isLoading","System.Boolean")))++loaded;
        pending="garment assembly ("+std::to_string(loaded)+"/"+std::to_string(parts.size())+" parts ready)";
        return !parts.empty()&&loaded==parts.size();
    }
    static void FaceMap(Runtime& r,Face& face) {
        auto* source=Invoke(r,face.source.Get(r),"get_sharedMesh","UnityEngine.Mesh");
        auto* target=Invoke(r,face.target.Get(r),"get_sharedMesh","UnityEngine.Mesh");
        if(!Alive(r,source)||!Alive(r,target))return;
        face.sourceMesh=Ref(r,source);face.targetMesh=Ref(r,target);face.indices.clear();
        std::map<std::string,int> names;
        const auto count=r.Value<int>(Invoke(r,source,"get_blendShapeCount","System.Int32"));
        for(int i=0;i<count;++i)names[r.View().ReadString(Invoke(r,source,"GetBlendShapeName","System.String",{"System.Int32"},{&i})).value_or("")]=i;
        const auto targetCount=r.Value<int>(Invoke(r,target,"get_blendShapeCount","System.Int32"));
        for(int i=0;i<targetCount;++i) {
            const auto name=r.View().ReadString(Invoke(r,target,"GetBlendShapeName","System.String",{"System.Int32"},{&i})).value_or("");
            if(auto found=names.find(name);found!=names.end()){face.indices.emplace_back(found->second,i);}
        }
    }
    static void Faces(Runtime& r,Actor& actor,Object* targetAvatar) {
        std::map<std::string,Object*> targets;
        for(auto* renderer:r.Items(Invoke(r,targetAvatar,"get_allRenderers","System.Collections.Generic.IEnumerable<UnityEngine.SkinnedMeshRenderer>"),128))targets[Name(r,renderer)]=renderer;
        for(auto* renderer:r.Items(Invoke(r,actor.source.Get(r),"get_allRenderers","System.Collections.Generic.IEnumerable<UnityEngine.SkinnedMeshRenderer>"),128)) {
            const auto name=Name(r,renderer);
            if(name!="mesh_head"&&name!="mesh_eye"&&name!="mesh_eyebrow"&&name!="mesh_face")continue;
            auto found=targets.find(name);if(found==targets.end())continue;
            Face face{Ref(r,renderer),Ref(r,found->second),{},{},{}};FaceMap(r,face);actor.faces.push_back(std::move(face));
        }
    }
    static void FacePose(Runtime& r,Actor& actor) {
        for(auto& face:actor.faces) {
            auto* source=face.source.Get(r);auto* target=face.target.Get(r);
            if(!Alive(r,source)||!Alive(r,target))continue;
            if(Invoke(r,source,"get_sharedMesh","UnityEngine.Mesh")!=face.sourceMesh.Get(r)||
               Invoke(r,target,"get_sharedMesh","UnityEngine.Mesh")!=face.targetMesh.Get(r))FaceMap(r,face);
            for(std::size_t i=0;i<face.indices.size();++i) {
                auto from=face.indices[i].first,to=face.indices[i].second;
                auto weight=r.Value<float>(Invoke(r,source,"GetBlendShapeWeight","System.Single",{"System.Int32"},{&from}));
                // Native face controllers may rewrite the target between pose passes.
                // Compare the live target, so a steady source can still repair that write.
                const auto current=r.Value<float>(Invoke(r,target,"GetBlendShapeWeight","System.Single",{"System.Int32"},{&to}));
                if(std::abs(weight-current)<.001f)continue;
                Invoke(r,target,"SetBlendShapeWeight","System.Void",{"System.Int32","System.Single"},{&to,&weight});
            }
        }
    }
    std::string SourceBone(int unit,const std::string& target)const {
        auto profile=garmentProfiles.find(unit);if(profile==garmentProfiles.end())return target;
        auto found=profile->second.aliases.find(target);return found==profile->second.aliases.end()?target:found->second;
    }
    void Garments(Runtime& r,Actor& actor,const std::map<std::string,BoneInfo>& live,
        const std::map<std::string,BoneInfo>& target,const std::map<std::string,Matrix>& sourceRest,
        const std::map<std::string,Matrix>& targetRest) {
        const auto foundProfile=garmentProfiles.find(actor.spec.unit);if(foundProfile==garmentProfiles.end())return;const auto& garmentProfile=foundProfile->second;
        // Bind the loose sleeve driver to the transforms actually used by the lace
        // renderer, rather than assuming its part palette equals the base bone map.
        std::map<std::string,BoneInfo> sleeveSkin;
        if(std::any_of(garmentProfile.helpers.begin(),garmentProfile.helpers.end(),[](const auto& h){return h.kind=="sleeve";})){
            auto* root=actor.root.Get(r);const auto inverseRoot=Inverse(World(r,root));
            for(auto* renderer:r.Items(Invoke(r,actor.avatar.Get(r),"get_allRenderers","System.Collections.Generic.IEnumerable<UnityEngine.SkinnedMeshRenderer>"),128)){
                if(Name(r,renderer)!="mesh_clothtrans02")continue;
                auto bones=r.Items(Invoke(r,renderer,"get_bones","UnityEngine.Transform[]"),2048);auto* mesh=Invoke(r,renderer,"get_sharedMesh","UnityEngine.Mesh");auto binds=r.Items(Invoke(r,mesh,"get_bindposes","UnityEngine.Matrix4x4[]"),2048);
                Require(bones.size()==binds.size(),"Lace sleeve palette and bind-pose counts differ");auto rendererModel=Multiply(inverseRoot,World(r,Transform(r,renderer)));
                for(std::size_t i=0;i<bones.size();++i){auto* bone=bones[i];if(!Alive(r,bone))continue;auto name=Name(r,bone);if(name.find("ClothSleeve")==std::string::npos)continue;
                    auto path=name;auto* parent=Invoke(r,bone,"get_parent","UnityEngine.Transform");
                    for(int depth=0;parent&&parent!=root&&depth<64;++depth){path=Name(r,parent)+"/"+path;parent=Invoke(r,parent,"get_parent","UnityEngine.Transform");}
                    sleeveSkin.emplace(name,BoneInfo{bone,std::move(path),Multiply(rendererModel,Inverse(r.Value<Matrix>(binds[i],"UnityEngine.Matrix4x4")))});
                }
            }
            Require(!sleeveSkin.empty(),"The lace sleeve skin palette is unavailable");
            if(log)log("Dorm lace sleeves: driving "+std::to_string(sleeveSkin.size())+" renderer palette bones");
        }
        std::map<std::string,std::size_t> anchors;
        auto anchor=[&](const std::string& bone){
            std::string name=SourceBone(actor.spec.unit,bone);auto from=live.find(name);auto reference=sourceRest.find(name);
            // A special sleeve's helper name is not necessarily a world skin bone.
            // Resolve only this outfit's inspected alternatives, with a bind reference.
            if((from==live.end()||reference==sourceRest.end())&&garmentProfile.candidates.contains(bone))
                for(const auto& candidate:garmentProfile.candidates.at(bone)){
                    const auto& alternative=candidate;
                    if(live.contains(alternative)&&sourceRest.contains(alternative)){name=alternative;from=live.find(name);reference=sourceRest.find(name);break;}
                }
            while(from!=live.end()&&reference==sourceRest.end()){
                const auto slash=from->second.path.find_last_of('/');if(slash==std::string::npos)break;
                auto parent=from->second.path.substr(0,slash);auto parentName=LeafName(parent);if(parentName.empty()||parentName==name)break;
                // An arm anchor must never silently fall back to the spine/hips.
                if(bone.find("Arm")!=std::string::npos&&parentName.find("Arm")==std::string::npos&&parentName.find("Shoulder")==std::string::npos)break;
                name=parentName;from=live.find(name);reference=sourceRest.find(name);
            }
            Require(from!=live.end()&&reference!=sourceRest.end(),"Garment anchor missing: "+bone);
            auto [it,added]=anchors.try_emplace(name,actor.anchors.size());
            if(added)actor.anchors.push_back({Ref(r,from->second.transform),Inverse(reference->second)});
            return it->second;
        };
        std::set<Object*> driven;
        for(const auto& entry:garmentProfile.helpers) {
            const auto name=entry.bone;
            // Locate rings are guides for dorm-specific stocking animations. Drive
            // the actual skin palette here, after the native mapper has run.
            if(name.find("StockingLocate")!=std::string::npos)continue;
            auto to=target.find(name);auto rest=targetRest.find(name);auto skin=sleeveSkin.find(name);
            if(skin==sleeveSkin.end()&&(to==target.end()||rest==targetRest.end()))continue;
            const auto& binding=skin!=sleeveSkin.end()?skin->second:to->second;
            Garment g;g.target=Ref(r,binding.transform);g.rest=skin!=sleeveSkin.end()?skin->second.modelRest:rest->second;g.externalMotion=garmentProfile.externalMotion;
            g.scale=entry.scale;g.stocking=entry.kind=="stocking";
            const auto parentName=ParentName(binding.path);
            g.skirt=entry.kind=="skirt"&&entry.free.value_or(parentName.find("ClothSkirt")!=std::string::npos);
            g.sleeve=entry.kind=="sleeve"&&parentName.find("ClothSleeve")!=std::string::npos;
            if(entry.dynamics.has_value()){const auto& dynamics=*entry.dynamics;g.stiffness=dynamics.stiffness;g.damping=dynamics.damping;g.maxOffset=dynamics.maxOffset;g.waistFollow=dynamics.waistFollow;
                Require(g.stiffness>g.damping*g.damping*.25f&&g.damping>0&&g.maxOffset>0&&g.maxOffset<=.1f&&g.waistFollow>=0&&g.waistFollow<=1,"Invalid garment inertia parameters");}
            g.depth=static_cast<std::size_t>(std::count(binding.path.begin(),binding.path.end(),'/'));
            if(g.skirt)g.waistAnchor=anchor("Hips");
            float total{};
            for(const auto& [bone,value]:entry.weights) {
                float weight=value;g.weights.emplace_back(anchor(bone),weight);total+=weight;
            }
            Require(std::abs(total-1)<.001f,"Garment weights are not normalized");
            if(!entry.surfaces.empty()&&(entry.kind!="sleeve"||g.sleeve)){
                g.proxyLocal=entry.proxy;g.contactProxies=entry.contactProxies;
                // Give the lace a 5 mm skin clearance at folded elbows.
                g.margin=entry.kind=="stocking"?.004f:g.sleeve?.005f:.008f;
                g.frontPanel=entry.frontPanel;
                if(g.frontPanel)g.margin=.014f;
                for(const auto& surface:entry.surfaces){
                    std::array<SurfaceVertex,3> vertices;
                    for(int i=0;i<3;++i){const auto& v=surface.at(i);
                        vertices[i].position=v.position;vertices[i].normal=v.normal;
                        for(const auto& [bone,w]:v.weights)vertices[i].weights.emplace_back(anchor(bone),w);
                    }
                    g.surfaces.push_back(std::move(vertices));
                }
            }
            if(entry.preserveRestGap&&!g.surfaces.empty()){
                // A stocking proxy is an average of surrounding fabric vertices and
                // can lie inside the skin even when the fabric already fits correctly.
                // Preserve that native gap instead of pushing the whole ankle ring out.
                using namespace garment_math;g.preserveRestGap=true;
                auto proxy=Point(g.rest,g.proxyLocal);float nearest=std::numeric_limits<float>::max();
                for(const auto& surface:g.surfaces){
                    auto q=Closest(proxy,surface[0].position,surface[1].position,surface[2].position);
                    auto delta=Sub(proxy,q);float distance=Dot(delta,delta);
                    if(distance<nearest){nearest=distance;auto n=Normal(Add(Add(surface[0].normal,surface[1].normal),surface[2].normal));g.margin=Dot(delta,n)+.00125f;}
                }
            }
            driven.insert(binding.transform);actor.garments.push_back(std::move(g));
        }
        std::erase_if(actor.bones,[&](auto& b){return driven.contains(b.target.Get(r));});
        std::stable_sort(actor.garments.begin(),actor.garments.end(),[](const auto& a,const auto& b){return a.depth<b.depth;});
        for(const auto* side:{"Left","Right"}) {
            const std::string prefix=side;
            for(const auto& segment:std::vector<std::tuple<std::string,std::string,float>>{
                {prefix+"UpLeg",prefix+"Leg",.065f},{prefix+"Leg",prefix+"Foot",.045f}}) {
                auto a=target.find(std::get<0>(segment)),b=target.find(std::get<1>(segment));
                if(a!=target.end()&&b!=target.end())actor.capsules.push_back({Ref(r,a->second.transform),Ref(r,b->second.transform),std::get<2>(segment)});
            }
        }
        for(const auto& capsule:garmentProfile.capsules){
            auto a=target.find(capsule.start),b=target.find(capsule.end);
            if(a!=target.end()&&b!=target.end())actor.capsules.push_back({Ref(r,a->second.transform),Ref(r,b->second.transform),capsule.radius,true});
        }
        if(log)log("Dorm garments: "+std::to_string(actor.garments.size())+" skin helpers driven by "+std::to_string(actor.anchors.size())+" body anchors");
    }
    static Quat Rotation(Runtime&,const Matrix& m){return MatrixRotation(m);}
    void TailBind(Runtime& r,Actor& actor,const std::map<std::string,BoneInfo>& live,
        const std::map<std::string,BoneInfo>& target,const std::map<std::string,Matrix>& sourceRest,
        const std::map<std::string,Matrix>& targetRest){
        if(tailProfile.empty()||actor.spec.unit!=tailProfile.at("unit").get<int>())return;
        auto from=tailProfile.at("source").get<std::vector<std::string>>(),to=tailProfile.at("target").get<std::vector<std::string>>();
        for(const auto& name:from)if(!live.contains(name)||!sourceRest.contains(name)){if(log)log("Dorm tail: source chain unavailable: "+name);return;}
        for(const auto& name:to)if(!target.contains(name)||!targetRest.contains(name)){if(log)log("Dorm tail: display chain unavailable: "+name);return;}
        std::vector<Vec3> a,b;for(const auto& name:from)a.push_back(Translation(sourceRest.at(name)));for(const auto& name:to)b.push_back(Translation(targetRest.at(name)));
        const auto sourceArc=tail_math::Arc(a),targetArc=tail_math::Arc(b);
        for(const auto& name:from)actor.tailSources.push_back({Ref(r,live.at(name).transform),Inverse(sourceRest.at(name))});
        for(std::size_t i=0;i<to.size();++i){const auto& bone=target.at(to[i]);auto parent=ParentName(bone.path);
            Require(targetRest.contains(parent),"Tail parent bind reference unavailable: "+parent);
            auto local=Multiply(Inverse(targetRest.at(parent)),targetRest.at(to[i]));
            auto scale=r.Value<Vec3>(Invoke(r,bone.transform,"get_localScale","UnityEngine.Vector3"),"UnityEngine.Vector3");
            actor.tailTargets.push_back({Ref(r,bone.transform),Translation(local),scale,Rotation(r,targetRest.at(to[i])),tail_math::Locate(sourceArc,targetArc[i])});
        }
        if(log)log("Dorm tail: "+std::to_string(from.size())+" source joints -> "+std::to_string(to.size())+" display joints; rest length preserved");
    }
    static void TailPose(Runtime& r,Actor& actor,const Matrix& inverse,const Matrix& displayWorld){
        if(actor.tailTargets.empty())return;
        auto& deformation=actor.tailScratch;deformation.clear();deformation.reserve(actor.tailSources.size());for(auto& source:actor.tailSources){auto* bone=source.bone.Get(r);Require(Alive(r,bone),"A tail bone was replaced; rebuild the display");deformation.push_back(Rotation(r,Multiply(Multiply(inverse,World(r,bone)),source.inverseRest)));}
        auto root=Rotation(r,displayWorld);
        // Set parents before children, preserve the dorm chain's own offsets/scale,
        // and resample model-space rotation deltas rather than source positions.
        for(auto& target:actor.tailTargets){auto* bone=target.bone.Get(r);Require(Alive(r,bone),"A display tail bone was replaced; rebuild the display");auto sample=target.sample;
            auto delta=tail_math::Slerp(deformation[sample.lower],deformation[sample.upper],sample.fraction);
            auto rotation=tail_math::Multiply(root,tail_math::Multiply(delta,target.restRotation));
            Invoke(r,bone,"set_localPosition","System.Void",{"UnityEngine.Vector3"},{&target.localPosition});
            Invoke(r,bone,"set_localScale","System.Void",{"UnityEngine.Vector3"},{&target.localScale});
            Invoke(r,bone,"set_rotation","System.Void",{"UnityEngine.Quaternion"},{&rotation});
        }
    }
    static Vec3 Translation(const Matrix& m){return {m.At(0,3),m.At(1,3),m.At(2,3)};}
    static float Distance(Vec3 a,Vec3 b){return std::sqrt((a.x-b.x)*(a.x-b.x)+(a.y-b.y)*(a.y-b.y)+(a.z-b.z)*(a.z-b.z));}
    static void OutsideCapsule(Vec3& p,Vec3 a,Vec3 b,float radius) {
        Vec3 v{b.x-a.x,b.y-a.y,b.z-a.z};float length=v.x*v.x+v.y*v.y+v.z*v.z;
        float t=length>1e-8f?std::clamp(((p.x-a.x)*v.x+(p.y-a.y)*v.y+(p.z-a.z)*v.z)/length,0.f,1.f):0;
        Vec3 c{a.x+t*v.x,a.y+t*v.y,a.z+t*v.z};float d=Distance(p,c);
        if(d<radius&&d>1e-6f){float s=radius/d;p={c.x+(p.x-c.x)*s,c.y+(p.y-c.y)*s,c.z+(p.z-c.z)*s};}
    }
    void GarmentPose(Runtime& r,Actor& actor,const Matrix& inverse,const Matrix& displayWorld) {
        if(actor.garments.empty())return;
        auto& deformation=actor.anchorScratch;deformation.clear();deformation.reserve(actor.anchors.size());
        for(auto& anchor:actor.anchors)deformation.push_back(Multiply(Multiply(inverse,World(r,anchor.source.Get(r))),anchor.inverseRest));
        const auto now=std::chrono::steady_clock::now();
        const float elapsed=std::chrono::duration<float>(now-actor.lastPose).count();actor.lastPose=now;
        auto& volumes=actor.volumeScratch;volumes.clear();volumes.reserve(actor.capsules.size());
        const float scale=std::sqrt(displayWorld.At(0,0)*displayWorld.At(0,0)+displayWorld.At(1,0)*displayWorld.At(1,0)+displayWorld.At(2,0)*displayWorld.At(2,0));
        for(auto& c:actor.capsules)volumes.push_back({Translation(World(r,c.start.Get(r))),Translation(World(r,c.end.Get(r))),c.radius*scale,c.arm});
        auto& poses=actor.garmentScratch;poses.clear();poses.reserve(actor.garments.size());
        for(auto& garment:actor.garments) {
            Matrix blend;
            for(auto [index,weight]:garment.weights)for(int i=0;i<16;++i)blend.v[i]+=deformation[index].v[i]*weight;
            // Pin the waist roots; free skirt descendants mostly follow the pelvis.
            // Keep some native leg response, then let contact resolve actual overlap.
            if(garment.skirt)for(int i=0;i<16;++i)blend.v[i]=blend.v[i]*(1-garment.waistFollow)+deformation[garment.waistAnchor].v[i]*garment.waistFollow;
            auto matrix=Multiply(displayWorld,Multiply(blend,garment.rest));Vec3 goal=Translation(matrix);
            const bool moving=garment.skirt||garment.sleeve;
            if(moving&&inertiaEnabled&&garment.externalMotion&&garment.externalReady&&elapsed<=.1f){
                using namespace garment_math;
                auto local=r.Value<Vec3>(Invoke(r,garment.target.Get(r),"get_localPosition","UnityEngine.Vector3"),"UnityEngine.Vector3");
                auto rotation=r.Value<Quat>(Invoke(r,garment.target.Get(r),"get_localRotation","UnityEngine.Quaternion"),"UnityEngine.Quaternion");
                auto* parent=Invoke(r,garment.target.Get(r),"get_parent","UnityEngine.Transform");auto parentWorld=World(r,parent);float allowance=.01f*scale;
                goal=Add(goal,BoundedPush(Point(parentWorld,Sub(local,garment.lastLocalPosition),0),allowance));
                auto delta=tail_math::Normalize(tail_math::Multiply(rotation,Conjugate(garment.lastLocalRotation)));if(delta.w<0)delta={-delta.x,-delta.y,-delta.z,-delta.w};float angle=2*std::acos(std::clamp(delta.w,-1.f,1.f));
                if(angle>.15f)delta=tail_math::Slerp({},delta,.15f/angle);auto parentRotation=Rotation(r,parentWorld);
                RotateBasis(matrix,tail_math::Multiply(tail_math::Multiply(parentRotation,delta),Conjugate(parentRotation)));
            }
            if(moving) {
                if(!inertiaEnabled||!garment.initialized||elapsed>.1f||Distance(goal,garment.position)>.5f){garment.position=goal;garment.velocity={};garment.initialized=true;}
                else {
                    skirt_motion::Step(garment.position,garment.velocity,goal,elapsed,garment.stiffness,garment.damping);
                    skirt_motion::Limit(garment.position,garment.velocity,goal,garment.maxOffset*scale);
                }
                matrix.At(0,3)=garment.position.x;matrix.At(1,3)=garment.position.y;matrix.At(2,3)=garment.position.z;
            }
            poses.emplace_back(garment.target.Get(r),matrix);
        }
        for(std::size_t i=0;i<poses.size();++i) {
            WritePose(r,poses[i].first,poses[i].second);
            Invoke(r,poses[i].first,"set_localScale","System.Void",{"UnityEngine.Vector3"},{&actor.garments[i].scale});
        }
        for(auto& garment:actor.garments){
            using namespace garment_math;const bool moving=garment.skirt||garment.sleeve;
            auto matrix=World(r,garment.target.Get(r));if(moving)garment.position=Translation(matrix);
            float budget=(moving?std::clamp(garment.maxOffset,.012f,.06f):garment.preserveRestGap?.004f:.012f)*scale;
            if(moving){
                if(garment.surfaces.empty())for(int pass=0;pass<2;++pass)for(const auto& c:volumes){
                    if(c.arm!=garment.sleeve)continue;
                    const auto before=garment.position;Vec3 outside=before;OutsideCapsule(outside,c.a,c.b,c.radius);
                    auto push=BoundedPush(Sub(outside,before),budget);garment.position=Add(before,push);matrix.At(0,3)=garment.position.x;matrix.At(1,3)=garment.position.y;matrix.At(2,3)=garment.position.z;
                    const float correction=Distance(before,garment.position);
                    if(correction>1e-6f){
                        Vec3 n{(garment.position.x-before.x)/correction,(garment.position.y-before.y)/correction,(garment.position.z-before.z)/correction};
                        float speed=garment.velocity.x*n.x+garment.velocity.y*n.y+garment.velocity.z*n.z;
                        if(speed<0){garment.velocity.x-=speed*n.x;garment.velocity.y-=speed*n.y;garment.velocity.z-=speed*n.z;}
                    }
                }
            }
            if(!garment.surfaces.empty()){
                using namespace garment_math;
                for(int pass=0;pass<(moving?6:2);++pass){
                    Vec3 proxy=Point(matrix,garment.proxyLocal),closest{},outward{};float nearest=.15f*.15f*scale*scale;
                    Vec3 contact{},contactNormal{};float contactDistance=nearest;
                    for(const auto& surface:garment.surfaces){
                        std::array<Vec3,3> points;Vec3 normal{};
                        for(int i=0;i<3;++i){Matrix d;
                            for(auto [index,w]:surface[i].weights)for(int j=0;j<16;++j)d.v[j]+=deformation[index].v[j]*w;
                            points[i]=Point(displayWorld,Point(d,surface[i].position));
                            normal=Add(normal,Point(displayWorld,Point(d,surface[i].normal,0),0));
                        }
                        Vec3 q=Closest(proxy,points[0],points[1],points[2]);float distance=Dot(Sub(proxy,q),Sub(proxy,q));
                        auto n=Normal(normal);
                        if(garment.stocking){auto face=Normal(Cross(Sub(points[1],points[0]),Sub(points[2],points[0])));if(Dot(face,n)<0)face=Scale(face,-1);n=Normal(Add(n,face));}
                        float signedDistance=Dot(Sub(proxy,q),n);
                        // A nearby outside torso must not mask penetration into a thigh.
                        // Limit tangential reach so a distant triangle plane cannot push cloth.
                        if(moving&&signedDistance<garment.margin*scale&&distance-signedDistance*signedDistance<.03f*.03f*scale*scale&&distance<contactDistance){contactDistance=distance;contact=q;contactNormal=n;}
                        if(distance<nearest){nearest=distance;closest=q;outward=n;}
                    }
                    if(Dot(contactNormal,contactNormal)>.5f){closest=contact;outward=contactNormal;}
                    if(Dot(outward,outward)<.5f)break;
                    float signedDistance=Dot(Sub(proxy,closest),outward),clearance=garment.margin*scale;
                    // Skirt contact only moves outwards; pulling a front panel back to a
                    // nearby torso surface can drag it through a turning thigh.
                    // Only inspected ankle rings may close an excessive gap;
                    // skirts and sleeves retain outward-only exclusion.
                    float correction=ClearanceCorrection(signedDistance,clearance,scale,garment.preserveRestGap);
                    if(correction==0)break;
                    Vec3 push=BoundedPush(Scale(outward,correction),budget);if(Dot(push,push)<1e-12f)break;
                    matrix.At(0,3)+=push.x;matrix.At(1,3)+=push.y;matrix.At(2,3)+=push.z;
                    if(moving){garment.position=Add(garment.position,push);float speed=Dot(garment.velocity,outward);if(speed<0)garment.velocity=Sub(garment.velocity,Scale(outward,speed));}
                }
            }
            // Broad leg exclusion remains active even when a local body triangle
            // is available: large knee bends can move beyond that sampled patch.
            if(moving&&!garment.surfaces.empty()){
                using namespace garment_math;
                for(int pass=0;pass<2;++pass)for(const auto& volume:volumes){
                    if(volume.arm!=garment.sleeve)continue;
                    // The mean cloth point can miss the inside edge at a folded elbow.
                    // Sample only that local edge and apply the strongest bounded push.
                    Vec3 push{};
                    auto sample=[&](Vec3 local){auto proxy=Point(matrix,local),outside=proxy;
                        OutsideCapsule(outside,volume.a,volume.b,volume.radius+garment.margin*scale);
                        auto candidate=BoundedPush(Sub(outside,proxy),budget);if(Dot(candidate,candidate)>Dot(push,push))push=candidate;};
                    sample(garment.proxyLocal);for(const auto& local:garment.contactProxies)sample(local);
                    if(Dot(push,push)<1e-12f)continue;
                    matrix.At(0,3)+=push.x;matrix.At(1,3)+=push.y;matrix.At(2,3)+=push.z;
                    garment.position=Add(garment.position,push);auto normal=Normal(push);float speed=Dot(garment.velocity,normal);
                    if(speed<0)garment.velocity=Sub(garment.velocity,Scale(normal,speed));
                }
            }
            Vec3 position=Translation(matrix);Invoke(r,garment.target.Get(r),"set_position","System.Void",{"UnityEngine.Vector3"},{&position});
            if(moving&&garment.externalMotion&&inertiaEnabled){garment.lastLocalPosition=r.Value<Vec3>(Invoke(r,garment.target.Get(r),"get_localPosition","UnityEngine.Vector3"),"UnityEngine.Vector3");garment.lastLocalRotation=r.Value<Quat>(Invoke(r,garment.target.Get(r),"get_localRotation","UnityEngine.Quaternion"),"UnityEngine.Quaternion");garment.externalReady=true;}
        }
    }
    static void Restore(Runtime& r,Actor& actor) {
        CleanupBatch cleanup;
        for(auto it=actor.hidden.begin();it!=actor.hidden.end();) {
            bool done=false;
            cleanup.Step([&]{if(Alive(r,it->renderer.Get(r)))Invoke(r,it->token.Get(r),"Cancel","System.Boolean");done=true;});
            if(done)it=actor.hidden.erase(it);else ++it;
        }
        cleanup.Step([&]{
            if(actor.cullingChanged&&Alive(r,actor.animator.Get(r)))
                Invoke(r,actor.animator.Get(r),"set_cullingMode","System.Void",{"UnityEngine.AnimatorCullingMode"},{&actor.oldCulling});
            actor.cullingChanged=false;
        });
        cleanup.Finish();
    }
    static void Deactivate(Runtime& r,Actor& actor) {
        if(!Alive(r,actor.root.Get(r)))return;
        bool visible=false;
        Invoke(r,Invoke(r,actor.root.Get(r),"get_gameObject","UnityEngine.GameObject"),"SetActive","System.Void",{"System.Boolean"},{&visible});
    }
    void FailActor(Runtime& r,Actor& actor,const std::string& reason) {
        actor.failed=true;actor.ready=false;error=reason;
        try {Deactivate(r,actor);} catch(const std::exception& e){error+="; hide display: "+std::string(e.what());}
        try {Restore(r,actor);} catch(const std::exception& e){error+="; restore source: "+std::string(e.what());}
        if(log)log("Dorm display failed: "+error);
    }
    static void Release(Runtime& r,Actor& actor) {
        CleanupBatch cleanup;actor.ready=false;
        cleanup.Step([&]{Deactivate(r,actor);});
        cleanup.Step([&]{Restore(r,actor);});
        cleanup.Step([&]{if(actor.cancellation)Invoke(r,actor.cancellation.Get(r),"Cancel","System.Void");});
        cleanup.Step([&]{if(actor.model&&actor.targetPool){bool recycle=false;
            Invoke(r,actor.targetPool.Get(r),"Free","System.Void",{kModel,"System.Boolean"},{actor.model.Get(r),&recycle});actor.model={};}});
        cleanup.Step([&]{if(actor.targetPool){Invoke(r,actor.targetPool.Get(r),"Clear","System.Void");actor.targetPool={};}});
        cleanup.Step([&]{if(actor.cancellation){Invoke(r,actor.cancellation.Get(r),"Dispose","System.Void");actor.cancellation={};}});
        cleanup.Finish();
        actor.nullableToken={};actor.task={};actor.avatar={};actor.root={};
        actor.bones.clear();actor.tailSources.clear();actor.tailTargets.clear();
        actor.garments.clear();actor.anchors.clear();actor.capsules.clear();actor.stocking.clear();actor.faces.clear();
    }
    static void HideSource(Runtime& r,Actor& actor) {
        auto* source=actor.source.Get(r);
        const auto renderers=r.Items(Invoke(r,source,"get_allRenderers","System.Collections.Generic.IEnumerable<UnityEngine.SkinnedMeshRenderer>"),128);
        Require(!renderers.empty(),"World actor renderers are not ready");
        auto layer=r.Enum("Lens.Gameplay.Managers.ERenderLayer","Editor");bool enabled=false;
        for(auto* renderer:renderers) {
            auto* token=r.Invoke(r.Method("Lens.Gameplay.Managers.RendererSetterExtension","AZSetEnable","@value",
                {"UnityEngine.Renderer","System.Boolean","Lens.Gameplay.Managers.ERenderLayer"},true),nullptr,{renderer,&enabled,&layer});
            actor.hidden.push_back({Ref(r,renderer),Ref(r,token)});
            Require(r.Value<bool>(Invoke(r,token,"get_isValid","System.Boolean")),"World display hiding was rejected");
        }
    }
    void Prepare(Runtime& r,Actor& actor) {
        auto* source=actor.source.Get(r);
        auto* sourceGo=Invoke(r,source,"get_gameObject","UnityEngine.GameObject");
        auto* model=actor.model.Get(r);
        auto* go=r.Invoke(r.Method("Lens.Framework.Avatar.IAvatar","get_gameObject","UnityEngine.GameObject"),model);
        auto* avatar=actor.avatar.Get(r);
        if(!PartsReady(r,avatar,actor.pending))return;
        if(!PartsReady(r,source,actor.pending)){actor.pending="source "+actor.pending;return;}
        actor.pending="skin reference binding";
        auto* sourceParent=Invoke(r,Transform(r,sourceGo),"get_parent","UnityEngine.Transform");actor.sourceParent=sourceParent?Ref(r,sourceParent):Ref{};
        Object* layerGo=sourceGo;const auto profile=garmentProfiles.find(actor.spec.unit);
        if(profile!=garmentProfiles.end()&&profile->second.soleAlignment)for(auto* renderer:r.Items(Invoke(r,source,"get_allRenderers","System.Collections.Generic.IEnumerable<UnityEngine.SkinnedMeshRenderer>"),128)){
            if(Name(r,renderer)!=profile->second.soleAlignment->sourceRenderer)continue;
            actor.sourceRenderer=Ref(r,renderer);actor.sourceMesh=Ref(r,Invoke(r,renderer,"get_sharedMesh","UnityEngine.Mesh"));layerGo=Invoke(r,renderer,"get_gameObject","UnityEngine.GameObject");break;
        }
        actor.sourceLayer=r.Value<int>(Invoke(r,layerGo,"get_layer","System.Int32"));
        Invoke(r,go,"set_layer","System.Void",{"System.Int32"},{&actor.sourceLayer});
        bool inactiveRenderers=true;auto* renderers=Invoke(r,go,"GetComponentsInChildren","UnityEngine.Component[]",{"System.Type","System.Boolean"},{r.SystemType("UnityEngine.Renderer"),&inactiveRenderers});
        for(auto* renderer:r.Items(renderers,256)){auto* rendererGo=Invoke(r,renderer,"get_gameObject","UnityEngine.GameObject");Invoke(r,rendererGo,"set_layer","System.Void",{"System.Int32"},{&actor.sourceLayer});}
        DisableAnimators(r,go);
        const auto live=Capture(r,sourceGo,true,source);
        const auto target=Capture(r,go,true,avatar);
        const auto reference=BindReferences(r,source,sourceGo);
        const auto targetReference=BindReferences(r,avatar,go);
        auto* sourceRig=Invoke(r,source,"get_bone","Lens.Gameplay.Managers.CostumeChangeManager.BoneSerializeData");
        actor.sourceRig=Ref(r,sourceRig);actor.sourceRigRoot=Ref(r,Invoke(r,sourceRig,"get_globalRoot","UnityEngine.Transform"));actor.sourceHips=Ref(r,Invoke(r,sourceRig,"get_hipsRoot","UnityEngine.Transform"));
        for(const char* name:{"Hips","LeftArmAdjust","RightArmAdjust","LeftForeArmAdjust","RightForeArmAdjust","LeftArmTwist","RightArmTwist","LeftForeArmTwist","RightForeArmTwist"})if(live.contains(name)){
            int hash=r.Value<int>(r.Invoke(r.Method("UnityEngine.Animator","StringToHash","System.Int32",{"System.String"},true),nullptr,{r.String(name)}));
            auto* bone=Invoke(r,sourceRig,"GetBone","UnityEngine.Transform",{"System.Int32"},{&hash});Require(bone==live.at(name).transform,"Source rig registry differs from live armature");actor.sourceWatches.push_back({hash,Ref(r,bone)});
        }

        Require(reference.contains("Hips") && live.contains("Hips") && target.contains("Hips"),"The two models have no unambiguous body rig");
        for(const auto& [name,bone]:target) {
            const auto sourceName=SourceBone(actor.spec.unit,name);const auto old=reference.find(sourceName);const auto current=live.find(sourceName);
            if(old==reference.end() || current==live.end())continue;
            // Reuse body animation, not the old costume's unrelated cloth hierarchy.
            if((name.find("Cloth")!=std::string::npos || name.find("Bloth")!=std::string::npos) && current->second.path!=bone.path && sourceName==name)continue;
            const auto rest=targetReference.find(name);
            if(rest==targetReference.end())continue;
            actor.bones.push_back({Ref(r,current->second.transform),Ref(r,bone.transform),
                Multiply(Inverse(old->second),rest->second),static_cast<std::size_t>(std::count(bone.path.begin(),bone.path.end(),'/'))});
        }
        std::stable_sort(actor.bones.begin(),actor.bones.end(),[](const auto& a,const auto& b){return a.depth<b.depth;});
        Require(actor.bones.size()>=40,"Insufficient mapped joints for a whole-body animation transfer");
        Garments(r,actor,live,target,reference,targetReference);
        TailBind(r,actor,live,target,reference,targetReference);
        actor.avatar=Ref(r,avatar);actor.root=Ref(r,Transform(r,go));
        Faces(r,actor,avatar);
        bool inactive=true;
        auto* mappers=Invoke(r,go,"GetComponentsInChildren","UnityEngine.Component[]",{"System.Type","System.Boolean"},
            {r.SystemType("Gameplay.Modules.HomeDorm.Runtime.StockingBonePositionMapper"),&inactive});
        for(auto* mapper:r.Items(mappers,8))actor.stocking.emplace_back(r,mapper);
        bool keep=false;
        Invoke(r,actor.root.Get(r),"SetParent","System.Void",{"UnityEngine.Transform","System.Boolean"},{Transform(r,sourceGo),&keep});
        Vec3 zero{},one{1,1,1};Quat rotation{};
        if(profile!=garmentProfiles.end()&&profile->second.soleAlignment){
            const auto& alignment=*profile->second.soleAlignment;
            auto sourceSole=SoleHeight(r,source,sourceGo,alignment.sourceRenderer),targetSole=SoleHeight(r,avatar,go,alignment.targetRenderer);
            if(sourceSole&&targetSole){zero.y=*sourceSole-*targetSole;Require(std::isfinite(zero.y),"Foot sole bounds are invalid");if(log)log("Dorm sole alignment: hero "+std::to_string(actor.spec.hero)+" offset="+std::to_string(zero.y));}
            else if(log)log("Dorm sole alignment: foot renderer unavailable; original height retained");
        }
        Invoke(r,actor.root.Get(r),"set_localPosition","System.Void",{"UnityEngine.Vector3"},{&zero});
        Invoke(r,actor.root.Get(r),"set_localRotation","System.Void",{"UnityEngine.Quaternion"},{&rotation});
        Invoke(r,actor.root.Get(r),"set_localScale","System.Void",{"UnityEngine.Vector3"},{&one});
        auto* playable=Invoke(r,source,"get_animator","Lens.Gameplay.Modules.BigWorld.PlayableAnimator.PlayableAnimator");
        auto* animator=playable?Invoke(r,playable,"get_animator","UnityEngine.Animator"):nullptr;
        if(Alive(r,animator)) {
            actor.animator=Ref(r,animator);actor.oldCulling=r.Value<int>(Invoke(r,animator,"get_cullingMode","UnityEngine.AnimatorCullingMode"));
            auto mode=r.Enum("UnityEngine.AnimatorCullingMode","AlwaysAnimate");
            Invoke(r,animator,"set_cullingMode","System.Void",{"UnityEngine.AnimatorCullingMode"},{&mode});actor.cullingChanged=true;
        }
        bool visible=false;
        Invoke(r,go,"SetActive","System.Void",{"System.Boolean"},{&visible});
        actor.ready=true;
        if(log)log("Dorm display: mapped "+std::to_string(actor.bones.size())+" joints for hero "+std::to_string(actor.spec.hero)+"; scope="+(actor.spec.slot<0?"preview":"world")+"; layer="+std::to_string(actor.sourceLayer));
    }
    void Poll(Runtime& r,Actor& actor) {
        if(actor.failed || actor.ready)return;
        Require(std::chrono::steady_clock::now()-actor.started<std::chrono::seconds(30),
            "Dorm display loading did not finish within 30 seconds: "+actor.pending);
        if(!actor.task) {
            // isStored is a reservation flag set by ModelManager._StoreOne before
            // Initialize, not its completion signal. Private pools never set it.
            // Initialize's completion callback publishes the loaded GameObject.
            if(!Alive(r,r.Ref(actor.targetPool.Get(r),"obj","UnityEngine.GameObject")))return;
            actor.pending="model instantiation";
            if(log)log("Dorm display: prefab asset ready for hero "+std::to_string(actor.spec.hero));
            bool priority=false;
            auto* task=Invoke(r,actor.targetPool.Get(r),"Get","@value",{"System.Nullable<System.Threading.CancellationToken>","System.Boolean"},
                {r.Api().v1.il2cpp_object_unbox(actor.nullableToken.Get(r)),&priority});
            actor.task=Ref(r,task);
        }
        if(!actor.model) {
            auto* awaiter=Invoke(r,actor.task.Get(r),"GetAwaiter","@value");
            if(!r.Value<bool>(Invoke(r,awaiter,"get_IsCompleted","System.Boolean")))return;
            auto* model=Invoke(r,awaiter,"GetResult",kModel);
            Require(model,"The game did not create the dorm display model");actor.model=Ref(r,model);
            auto* go=r.Invoke(r.Method("Lens.Framework.Avatar.IAvatar","get_gameObject","UnityEngine.GameObject"),model);
            actor.root=Ref(r,Transform(r,go));
            actor.avatar=Ref(r,Avatar(r,go));
            // Start calls Init in the game. Invoke that idempotent initialization
            // before deactivation so asynchronous parts can load while hidden.
            Invoke(r,actor.avatar.Get(r),"Init","System.Void");
            Deactivate(r,actor);
            actor.pending="garment assembly";
            if(log)log("Dorm display: model created and avatar initialized for hero "+std::to_string(actor.spec.hero));
        }
        Prepare(r,actor);
    }
    static void WritePose(Runtime& r,Object* target,const Matrix& matrix) {
        Vec3 position{matrix.At(0,3),matrix.At(1,3),matrix.At(2,3)};
        auto rotation=MatrixRotation(matrix);
        Invoke(r,target,"SetPositionAndRotation","System.Void",{"UnityEngine.Vector3","UnityEngine.Quaternion"},{&position,&rotation});
    }
    void Pose(Runtime& r) {
        const auto controlled=activeEntity?activeEntity(r):0;
        if(controlled!=lastControlled_){lastControlled_=controlled;refreshSources_=true;}
        for(auto& [slot,actor]:actors_) {
            if(!actor.ready || actor.failed)continue;
            auto* source=actor.source.Get(r);auto* root=actor.root.Get(r);
            if(!Alive(r,root))continue;
            try {
                auto* displayGo=Invoke(r,root,"get_gameObject","UnityEngine.GameObject");
                const bool sourceAlive=Alive(r,source);
                auto* sourceGo=sourceAlive?Invoke(r,source,"get_gameObject","UnityEngine.GameObject"):nullptr;
                const bool sourceActive=sourceAlive&&r.Value<bool>(Invoke(r,sourceGo,"get_activeInHierarchy","System.Boolean"));
                const bool wanted=ShouldDisplay(slot,sourceActive,actor.spec.sourceIdentity,controlled);
                if(slot>=0&&(!actor.visibilityKnown||actor.visible!=wanted)){
                    if(log)log("Dorm display visibility: hero "+std::to_string(actor.spec.hero)+(wanted?" shown":" hidden")+
                        "; source active="+std::to_string(sourceActive)+"; SDK identity match="+std::to_string(controlled!=0&&actor.spec.sourceIdentity==controlled));
                    actor.visibilityKnown=true;
                }
                if(!wanted){
                    bool no=false;Invoke(r,displayGo,"SetActive","System.Void",{"System.Boolean"},{&no});
                    actor.visible=false;actor.lastPose={};
                    for(auto& g:actor.garments){g.initialized=false;g.externalReady=false;g.velocity={};}
                    continue;
                }
                if(!actor.visible&&!SourceRigMatches(r,actor)){
                    actor.rebindRequired=true;refreshSources_=true;CleanupBatch cleanup;cleanup.Step([&]{Deactivate(r,actor);});cleanup.Step([&]{Restore(r,actor);});cleanup.Finish();continue;
                }
                const auto inverse=Inverse(World(r,Transform(r,source)));
                const auto displayWorld=World(r,root);
                // Snapshot source poses before writing anything to the independent display rig.
                auto& poses=actor.boneScratch;poses.clear();poses.reserve(actor.bones.size());
                for(auto& bone:actor.bones) {
                    auto* from=bone.source.Get(r);auto* to=bone.target.Get(r);
                    Require(Alive(r,from) && Alive(r,to),"A mapped bone was replaced; rebuild the display");
                    poses.emplace_back(to,Multiply(displayWorld,Multiply(Multiply(inverse,World(r,from)),bone.restCorrection)));
                }
                // Parents before children, independently of name/map order.
                for(const auto& [bone,matrix]:poses)WritePose(r,bone,matrix);
                FacePose(r,actor);
                GarmentPose(r,actor,inverse,displayWorld);
                TailPose(r,actor,inverse,displayWorld);
                if(actor.hidden.empty())HideSource(r,actor);
                if(!actor.visible){bool yes=true;Invoke(r,displayGo,"SetActive","System.Void",{"System.Boolean"},{&yes});actor.visible=true;}
            } catch(const std::exception& e) {
                FailActor(r,actor,e.what());
            }
        }
    }
    static CabbirdStatusV1 CABBIRD_CALL PoseRuntime(void* raw,const CabbirdIl2CppApiV2* api) noexcept {
        auto& owner=*static_cast<DisplayRetarget*>(raw);
        try {Require(api,"Display pose runtime unavailable");Runtime r(*api,&owner.metadata_,owner.il2cpp_);owner.Pose(r);if(owner.afterPose)owner.afterPose(r);return cabbird::sdk::Ok();}
        catch(const std::exception& e){owner.error=e.what();return {CABBIRD_STATUS_V1_FAILED};}
        catch(...){return {CABBIRD_STATUS_V1_FAILED};}
    }
    static void CABBIRD_CALL AfterLate(const CabbirdMethodInfoV1* method) {
        auto original=reinterpret_cast<void(CABBIRD_CALL*)(const CabbirdMethodInfoV1*)>(original_);
        auto* owner=active_.load();
        if(!owner){if(original)original(method);return;}
        CabbirdGenerationHandleV1 lease{};
        if(!cabbird::sdk::Succeeded(owner->hooks_->begin_callback(owner->hooks_->user,owner->hook_.handle,&lease))){if(original)original(method);return;}
        struct End {
            const CabbirdUnityMethodHookServiceV1* service;CabbirdGenerationHandleV1 lease;
            ~End(){static_cast<void>(service->end_callback(service->user,lease));}
        } end{owner->hooks_,lease};
        if(original)original(method);
        if(!owner->actors_.empty()&&!((owner->hook_.flags&CABBIRD_UNITY_METHOD_HOOK_V1_INTERPRETED)&&method!=owner->method_))
            static_cast<void>(owner->hooks_->with_runtime(owner->hooks_->user,lease,PoseRuntime,owner));
    }
    void Install(Runtime& r) {
        if(hook_.handle.id){Require(cabbird::sdk::Succeeded(hooks_->refresh(hooks_->user,hook_.handle)),"Display callback binding changed");return;}
        using cabbird::sdk::StringView;
        r.Invoke(r.Method("Lens.Framework.UpdateSource","EnsureAfterLateUpdateRunner","System.Void",{},true));
        method_=r.Method("Lens.Framework.UpdateSource","RunAfterLateUpdate","System.Void",{},true);
        CabbirdUnityMethodHookRequestV1 request{sizeof(request)};
        request.method={sizeof(request.method),CABBIRD_UNITY_METHOD_V1_STATIC,StringView("GameAssembly.dll"),StringView("Lens.Framework.UpdateSource"),
            StringView("RunAfterLateUpdate"),StringView("System.Void"),nullptr,0};
        request.detour=reinterpret_cast<void*>(AfterLate);request.passthrough=&original_;request.label=StringView("cabbird.special-dorm-outfit.display-pose");
        active_.store(this);
        const auto status=hooks_->create(hooks_->user,&request,&hook_);
        if(!cabbird::sdk::Succeeded(status)){
            active_.store(nullptr);
            std::string reason="Post-animation display callback unavailable (status "+std::to_string(status.code)+")";
            if(status.message.data&&status.message.size)reason+=": "+std::string(status.message.data,status.message.size);
            Require(false,reason);
        }
    }
public:
    std::string error;
    std::map<int,GarmentProfile> garmentProfiles;Json tailProfile;bool inertiaEnabled{true};
    std::function<void(Runtime&)> afterPose;
    std::function<std::uint64_t(Runtime&)> activeEntity;
    std::function<void(Runtime&)> beforeRelease;
    std::function<void(const std::string&)> log;
    void Bind(const CabbirdUnityMethodHookServiceV1* hooks,const CabbirdIl2CppServiceV2* il2cpp){hooks_=hooks;il2cpp_=il2cpp;}
    std::size_t Count()const{return actors_.size();}
    bool RequiresCleanup()const{return !actors_.empty()||hook_.handle.id!=0;}
    bool BindingDirty()const{return refreshSources_;}
    bool Pending()const{for(const auto& [slot,a]:actors_)if(a.rebindRequired||(!a.ready&&!a.failed))return true;return false;}
    std::set<Object*> OwnedAvatars(Runtime& r) {
        std::set<Object*> result;bool inactive=true;
        for(auto& [slot,actor]:actors_)if(actor.model) {
            auto* go=r.Invoke(r.Method("Lens.Framework.Avatar.IAvatar","get_gameObject","UnityEngine.GameObject"),actor.model.Get(r));
            if(!Alive(r,go))continue;
            auto* list=Invoke(r,go,"GetComponentsInChildren","UnityEngine.Component[]",{"System.Type","System.Boolean"},{r.SystemType(kAvatar),&inactive});
            for(auto* avatar:r.Items(list,16))result.insert(avatar);
        }
        return result;
    }
    std::size_t Ready()const {std::size_t n{};for(const auto& [slot,a]:actors_)if(a.ready&&!a.failed&&!a.hidden.empty())++n;return n;}
    std::map<int,std::pair<Object*,int>> Displays(Runtime& r) {
        std::map<int,std::pair<Object*,int>> result;
        for(auto& [slot,a]:actors_)if(a.ready&&!a.failed)result[slot]={a.avatar.Get(r),a.spec.unit};return result;
    }
    void Reconcile(Runtime& r,const std::vector<RetargetSpec>& wanted) {
        refreshSources_=false;std::vector<int> retired;
        for(auto& [slot,actor]:actors_){
            const auto found=std::find_if(wanted.begin(),wanted.end(),[&](const auto& v){return v.slot==slot&&v.source==actor.source.Get(r)&&v.sourcePath==actor.spec.sourcePath&&v.targetPath==actor.spec.targetPath&&v.sourceIdentity==actor.spec.sourceIdentity;});
            if(found==wanted.end()||actor.rebindRequired||(actor.ready&&!actor.failed&&!SourceRigMatches(r,actor)))retired.push_back(slot);
        }
        if(!retired.empty()&&beforeRelease)try{beforeRelease(r);}catch(...){
            auto failure=std::current_exception();CleanupBatch restore;for(int slot:retired){auto& actor=actors_.at(slot);actor.rebindRequired=true;restore.Step([&]{Deactivate(r,actor);});restore.Step([&]{Restore(r,actor);});}std::rethrow_exception(failure);
        }
        CleanupBatch cleanup;for(int slot:retired){bool done=false;cleanup.Step([&]{Release(r,actors_.at(slot));done=true;});if(done)actors_.erase(slot);}cleanup.Finish();
        if(!wanted.empty())try {Install(r);} catch(const std::exception& e) {
            for(auto& [slot,actor]:actors_)FailActor(r,actor,e.what());
            throw;
        }
        for(const auto& spec:wanted)if(!actors_.contains(spec.slot)) {
            auto& actor=actors_.try_emplace(spec.slot).first->second;actor.spec=spec;
            try {actor.source=Ref(r,spec.source);
                auto* cancellation=r.New("System.Threading.CancellationTokenSource");actor.cancellation=Ref(r,cancellation);
                auto* initialize=r.Method(kPool,"Initialize","System.Void",{"System.Action","System.Nullable<System.Threading.CancellationToken>","@enum32"});
                actor.nullableToken=Ref(r,NullableToken(r,cancellation,initialize));
                static_cast<void>(Pool(r,spec.targetPath,actor.nullableToken.Get(r),actor));
                if(log)log("Dorm display: loading "+spec.sourcePath+" -> "+spec.targetPath);
            }catch(const std::exception& e){error=e.what();try{Release(r,actor);}catch(...){error+="; partial actor cleanup pending";}if(log)log("Dorm display load failed: "+error);actor.failed=true;}
        }
    }
    // Scope cleanup runs after the host has removed/drained hooks. Do not drain this
    // hook from a normal Game update that might itself be inside its original call.
    void Shutdown(Runtime& r) {
        CleanupBatch cleanup;cleanup.Step([&]{Reconcile(r,{});});
        cleanup.Step([&]{if(hook_.handle.id) {
            const auto status=hooks_->release(hooks_->user,hook_.handle);
            Require(cabbird::sdk::Succeeded(status)||status.code==CABBIRD_STATUS_V1_NOT_FOUND,"Display callback release pending");
            hook_={sizeof(hook_)};
        }
        active_.store(nullptr);});
        cleanup.Finish();
    }
    void Tick(Runtime& r) {
        for(auto& [slot,actor]:actors_)try {Poll(r,actor);}catch(const std::exception& e){FailActor(r,actor,e.what());}
    }
    void Clear(Runtime& r) {Reconcile(r,{});error.clear();}
};
} // namespace special_dorm
