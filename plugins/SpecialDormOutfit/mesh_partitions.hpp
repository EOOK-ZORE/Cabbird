#pragma once
#include "display_retarget.hpp"
#include "outfit_profiles.hpp"
#include <functional>

namespace special_dorm {
class MeshPartitions {
 using Ref=ManagedRef;
 struct Part {Ref mesh,go,renderer,head;int blendShapes{};};
 struct SkinPoint {Vec3 position,normal;std::array<int,4> bones{};std::array<float,4> weights{};std::vector<Vec3> shapes;};
 struct ContactVertex {int index{};SkinPoint cloth;std::array<SkinPoint,3> skin;std::array<float,3> bary{};float margin{};};
 struct Contact {
  Ref renderer,mesh,body;std::map<int,Ref> bones;std::vector<Matrix> binds,matrices;
  std::vector<Vec3> positions,scratch;std::vector<ContactVertex> vertices;
  std::vector<float> bodyWeights,clothWeights;ReadableMesh::PositionBuffer upload;bool changed{};
 };
 struct Entry {Ref renderer,original,keep,originalBones;std::vector<Part> parts;std::vector<Contact> contacts;};
 std::map<int,Entry> entries_;
 static void Destroy(Runtime& r,Ref& ref){auto* object=ref.Get(r);if(Alive(r,object))r.Invoke(r.Method("UnityEngine.Object","Destroy","System.Void",{"UnityEngine.Object"},true),nullptr,{object});ref={};}
 static Matrix World(Runtime& r,Object* object){return r.Value<Matrix>(Invoke(r,object,"get_localToWorldMatrix","UnityEngine.Matrix4x4"),"UnityEngine.Matrix4x4");}
 static void Release(Runtime& r,Entry& e){
  CleanupBatch cleanup;bool detached=false;
  cleanup.Step([&]{auto* renderer=e.renderer.Get(r);if(Alive(r,renderer)&&Invoke(r,renderer,"get_sharedMesh","UnityEngine.Mesh")==e.keep.Get(r))Invoke(r,renderer,"set_sharedMesh","System.Void",{"UnityEngine.Mesh"},{e.original.Get(r)});detached=true;});
  cleanup.Step([&]{if(e.originalBones&&Alive(r,e.renderer.Get(r))){Invoke(r,e.renderer.Get(r),"set_bones","System.Void",{"UnityEngine.Transform[]"},{e.originalBones.Get(r)});e.originalBones={};}});
  for(auto& p:e.parts){cleanup.Step([&]{if(!p.go&&Alive(r,p.renderer.Get(r)))p.go=Ref(r,Invoke(r,p.renderer.Get(r),"get_gameObject","UnityEngine.GameObject"));});cleanup.Step([&]{auto* go=p.go.Get(r);if(Alive(r,go)){bool no=false;Invoke(r,go,"SetActive","System.Void",{"System.Boolean"},{&no});}});cleanup.Step([&]{Destroy(r,p.go);});cleanup.Step([&]{Destroy(r,p.mesh);});}
  cleanup.Step([&]{if(detached)Destroy(r,e.keep);});cleanup.Finish();
 }
 static void Triangles(Runtime& r,Object* mesh,const std::vector<int>& indices){
  int zero=0;Require(indices.size()<=static_cast<std::size_t>(std::numeric_limits<int>::max()),"Partition is too large");
  auto* array=ReadableMesh::Buffer(r,"System.Int32",indices.size(),indices.data(),sizeof(int));
  Invoke(r,mesh,"SetTriangles","System.Void",{"System.Int32[]","System.Int32"},{array,&zero});
  Require(r.Value<std::uint32_t>(Invoke(r,mesh,"GetIndexCount","System.UInt32",{"System.Int32"},{&zero}))==indices.size(),"Mesh partition index write was rejected");
 }
 static void Fill(Runtime& r,Object* array,Object* value,int count){auto* method=r.Method("System.Array","SetValue","System.Void",{"System.Object","System.Int32"});for(int i=0;i<count;++i)r.Invoke(method,array,{value,&i});}
 static std::map<std::string,Object*> Bones(Runtime& r,Object* avatar){
  auto* data=Invoke(r,avatar,"get_bone","Lens.Gameplay.Managers.CostumeChangeManager.BoneSerializeData");auto* list=r.NewGeneric("System.Collections.Generic.List`1",{"UnityEngine.Transform"});Invoke(r,data,"GetAllBonesNoAlloc","System.Void",{"System.Collections.Generic.List<UnityEngine.Transform>"},{list});
  std::map<std::string,Object*> bones;std::set<std::string> ambiguous;for(auto* bone:r.Items(list,2048)){auto name=r.View().ReadString(Invoke(r,bone,"get_name","System.String")).value_or("");auto [it,added]=bones.emplace(name,bone);if(!added&&it->second!=bone)ambiguous.insert(name);}for(const auto& name:ambiguous)bones.erase(name);return bones;
 }
 static Object* Palette(Runtime& r,Object* avatar,const std::vector<std::string>& names){
  auto bones=Bones(r,avatar);auto* result=r.Array(r.Class("UnityEngine.Transform"),names.size());auto* set=r.Method("System.Array","SetValue","System.Void",{"System.Object","System.Int32"});
  for(int i=0;i<static_cast<int>(names.size());++i){Require(bones.contains(names[i]),"Fitted garment bone unavailable or ambiguous: "+names[i]);r.Invoke(set,result,{bones.at(names[i]),&i});}return result;
 }
 using Shapes=std::vector<std::map<int,Vec3>>;
 static Shapes ShapeData(const NativeMeshData& data){Shapes result;for(const auto& shape:data.frames){std::map<int,Vec3> points;for(std::size_t i=0;i<shape.indices.size();++i)points.emplace(shape.indices[i],shape.positions[i]);result.push_back(std::move(points));}return result;}
 static SkinPoint PointData(const NativeMeshData& data,int index,const Shapes& shapes,const std::vector<int>& remap){
  Require(index>=0&&static_cast<std::size_t>(index)<data.positions.size(),"Contact vertex reference differs");const auto& w=data.weights.at(index);SkinPoint point;point.position=data.positions.at(index);point.normal=data.normals.at(index);
  for(int k=0;k<4;++k){point.weights[k]=w.weights[k];point.bones[k]=w.indices[k];if(point.weights[k]>0){Require(point.bones[k]>=0&&static_cast<std::size_t>(point.bones[k])<remap.size()&&remap[point.bones[k]]>=0,"Torso contact palette differs from native skin");point.bones[k]=remap[point.bones[k]];}}
  for(const auto& shape:shapes){auto it=shape.find(index);point.shapes.push_back(it==shape.end()?Vec3{}:it->second);}return point;
 }
 static Contact BuildContact(Runtime& r,Object* renderer,Object* mesh,Object* body,const NativeMeshData& data,const NativeMeshData& skin,const FittingRule& fitting){
  Contact c;c.renderer=Ref(r,renderer);c.mesh=Ref(r,mesh);c.body=Ref(r,body);c.positions=data.positions;c.scratch=c.positions;c.upload.Initialize(r,c.positions.size());
  auto bones=r.Items(Invoke(r,body,"get_bones","UnityEngine.Transform[]"),2048),clothBones=r.Items(Invoke(r,renderer,"get_bones","UnityEngine.Transform[]"),2048);Require(bones.size()==skin.bindposes.size(),"Torso skin palette count differs");std::map<Object*,int> lookup;
  std::vector<int> identity,remap;for(int i=0;i<static_cast<int>(bones.size());++i){lookup[bones[i]]=i;identity.push_back(i);Matrix m;std::copy(skin.bindposes[i].begin(),skin.bindposes[i].end(),m.v);c.binds.push_back(m);}for(auto* bone:clothBones){auto it=lookup.find(bone);remap.push_back(it==lookup.end()?-1:it->second);}
  auto skinShapes=ShapeData(skin),clothShapes=ShapeData(data);c.bodyWeights.resize(skinShapes.size());c.clothWeights.resize(clothShapes.size());c.matrices.resize(c.binds.size());std::set<int> used;
  for(std::size_t i=0;i<fitting.indices.size();++i){ContactVertex v;v.index=fitting.indices[i];v.cloth=PointData(data,v.index,clothShapes,remap);auto tri=fitting.triangles[i];v.bary=fitting.barycentric[i];v.margin=v.cloth.position.y<1.32f?.0035f:.0025f;if(fitting.decoration)v.margin+=.001f;
   for(int k=0;k<3;++k)v.skin[k]=PointData(skin,tri[k],skinShapes,identity);
   auto collect=[&](const SkinPoint& p){for(int k=0;k<4;++k)if(p.weights[k]>0)used.insert(p.bones[k]);};collect(v.cloth);for(const auto& p:v.skin)collect(p);c.vertices.push_back(std::move(v));
  }
  for(int index:used)c.bones.emplace(index,Ref(r,bones.at(index)));return c;
 }
 static Vec3 Shaped(const SkinPoint& p,const std::vector<float>& weights){auto v=p.position;for(std::size_t i=0;i<weights.size();++i)v=garment_math::Add(v,garment_math::Scale(p.shapes[i],weights[i]/100.f));return v;}
 static Matrix Blend(const SkinPoint& p,const std::vector<Matrix>& matrices){Matrix m;for(int k=0;k<4;++k)if(p.weights[k]>0)for(int j=0;j<16;++j)m.v[j]+=matrices.at(p.bones[k]).v[j]*p.weights[k];return m;}
 // Only the inverse linear action on a displacement is needed, not a 4x4 inverse.
 static Vec3 InversePush(const Matrix& m,Vec3 p){using namespace garment_math;Vec3 a{m.At(0,0),m.At(1,0),m.At(2,0)},b{m.At(0,1),m.At(1,1),m.At(2,1)},c{m.At(0,2),m.At(1,2),m.At(2,2)};auto bc=Cross(b,c);float det=Dot(a,bc);Require(std::abs(det)>1e-9f,"Contact skin transform is singular");return {Dot(p,bc)/det,Dot(p,Cross(c,a))/det,Dot(p,Cross(a,b))/det};}
 static void ContactPose(Runtime& r,Contact& c,std::map<Object*,Matrix>& world){
  using namespace garment_math;auto* renderer=c.renderer.Get(r);auto* body=c.body.Get(r);if(!Alive(r,renderer)||!Alive(r,body)||Invoke(r,renderer,"get_sharedMesh","UnityEngine.Mesh")!=c.mesh.Get(r))return;auto* go=Invoke(r,renderer,"get_gameObject","UnityEngine.GameObject");if(!r.Value<bool>(Invoke(r,go,"get_activeInHierarchy","System.Boolean")))return;
  for(auto& [i,ref]:c.bones){auto* bone=ref.Get(r);auto it=world.find(bone);if(it==world.end())it=world.emplace(bone,World(r,bone)).first;c.matrices[i]=Multiply(it->second,c.binds[i]);}
  auto weights=[&](Object* source,std::vector<float>& dest){for(int i=0;i<static_cast<int>(dest.size());++i)dest[i]=r.Value<float>(Invoke(r,source,"GetBlendShapeWeight","System.Single",{"System.Int32"},{&i}));};weights(body,c.bodyWeights);weights(renderer,c.clothWeights);
  std::copy(c.positions.begin(),c.positions.end(),c.scratch.begin());bool changed=false;
  for(const auto& v:c.vertices){std::array<Vec3,3> skin;Vec3 guide{};for(int k=0;k<3;++k){auto m=Blend(v.skin[k],c.matrices);skin[k]=Point(m,Shaped(v.skin[k],c.bodyWeights));guide=Add(guide,Scale(Point(m,v.skin[k].normal,0),v.bary[k]));}auto m=Blend(v.cloth,c.matrices);auto current=Point(m,Shaped(v.cloth,c.clothWeights));auto push=SurfaceCorrection(current,skin[0],skin[1],skin[2],guide,v.margin);
   if(Dot(push,push)>1e-12f){c.scratch[v.index]=Add(v.cloth.position,InversePush(m,push));changed=true;}
  }
  if(changed||c.changed)c.upload.Upload(r,c.mesh.Get(r),c.scratch);c.changed=changed;
 }
 static void Rigid(Runtime& r,Part& p,Object* avatar,Object* originalRenderer,const PartitionPart& spec){auto all=Bones(r,avatar);Require(all.contains(spec.rigidBone),"Accessory head bone is unavailable or ambiguous");auto* head=all.at(spec.rigidBone);auto* root=Invoke(r,avatar,"get_transform","UnityEngine.Transform");auto inverseRoot=Inverse(World(r,root));Matrix nativeBind;bool found=false;
  auto* go=Invoke(r,avatar,"get_gameObject","UnityEngine.GameObject");bool inactive=true;
  auto* renderers=Invoke(r,go,"GetComponentsInChildren","UnityEngine.Component[]",{"System.Type","System.Boolean"},{r.SystemType("UnityEngine.SkinnedMeshRenderer"),&inactive});
  for(auto* body:r.Items(renderers,128)){if(r.View().ReadString(Invoke(r,body,"get_name","System.String")).value_or("")!="mesh_cloth")continue;
   auto* mesh=Invoke(r,body,"get_sharedMesh","UnityEngine.Mesh");auto bones=r.Items(Invoke(r,body,"get_bones","UnityEngine.Transform[]"),2048),binds=r.Items(Invoke(r,mesh,"get_bindposes","UnityEngine.Matrix4x4[]"),2048);Require(bones.size()==binds.size(),"Body bind reference count differs");
   for(std::size_t i=0;i<bones.size();++i)if(bones[i]==head){nativeBind=Multiply(r.Value<Matrix>(binds[i],"UnityEngine.Matrix4x4"),Multiply(Inverse(Multiply(inverseRoot,World(r,Invoke(r,body,"get_transform","UnityEngine.Transform")))),Multiply(inverseRoot,World(r,Invoke(r,originalRenderer,"get_transform","UnityEngine.Transform")))));found=true;break;}
   if(found)break;
  }
  Require(found,"Native head skin reference unavailable");for(int i=0;i<16;++i)Require(std::abs(nativeBind.v[i]-spec.rigidBind[i])<.002f,"Native head bind reference differs from mask rule");
  auto shift=Matrix::Identity();shift.At(0,3)=spec.clearance.x;shift.At(1,3)=spec.clearance.y;shift.At(2,3)=spec.clearance.z;auto bind=Multiply(nativeBind,shift);
  int count=1,vertexCount=r.Value<int>(Invoke(r,p.mesh.Get(r),"get_vertexCount","System.Int32"));Invoke(r,p.mesh.Get(r),"set_boneWeights","System.Void",{"UnityEngine.BoneWeight[]"},{ReadableMesh::RigidWeights(r,static_cast<std::size_t>(vertexCount))});
  auto* bones=r.Array(r.Class("UnityEngine.Transform"),1);Fill(r,bones,head,1);auto* poses=ReadableMesh::Buffer(r,"UnityEngine.Matrix4x4",1,&bind,sizeof(bind));
  Invoke(r,p.mesh.Get(r),"set_bindposes","System.Void",{"UnityEngine.Matrix4x4[]"},{poses});Invoke(r,p.renderer.Get(r),"set_bones","System.Void",{"UnityEngine.Transform[]"},{bones});
  auto actualBones=r.Items(Invoke(r,p.renderer.Get(r),"get_bones","UnityEngine.Transform[]"),2048),actualPoses=r.Items(Invoke(r,p.mesh.Get(r),"get_bindposes","UnityEngine.Matrix4x4[]"),2048);Require(actualBones.size()==static_cast<std::size_t>(count)&&actualPoses.size()==static_cast<std::size_t>(count),"Rigid mask palette write was rejected");
  Require(actualBones[0]==head,"Rigid mask still uses a cloth bone");auto m=r.Value<Matrix>(actualPoses[0],"UnityEngine.Matrix4x4");for(int j=0;j<16;++j)Require(std::abs(m.v[j]-bind.v[j])<1e-5f,"Rigid mask bind-pose write was rejected");p.head=Ref(r,head);
 }
public:
 std::map<int,PartitionProfile> profiles;std::string error;std::function<void(const std::string&)> log;
 std::size_t Count()const{return entries_.size();}
 void Clear(Runtime& r){CleanupBatch cleanup;for(auto it=entries_.begin();it!=entries_.end();){bool done=false;cleanup.Step([&]{Release(r,it->second);done=true;});if(done)it=entries_.erase(it);else ++it;}cleanup.Finish();error.clear();}
 void Update(Runtime& r,const std::map<int,std::pair<Object*,int>>& displays,const std::function<void()>& beforeSplit){
  struct Wanted{Object* renderer;Object* avatar;const PartitionRule* rule;};std::map<int,Wanted> wanted;bool inactive=true;
  for(const auto& [slot,target]:displays)if(profiles.contains(target.second)&&Alive(r,target.first)){auto* go=Invoke(r,target.first,"get_gameObject","UnityEngine.GameObject");auto* list=Invoke(r,go,"GetComponentsInChildren","UnityEngine.Component[]",{"System.Type","System.Boolean"},{r.SystemType("UnityEngine.SkinnedMeshRenderer"),&inactive});
   for(auto* renderer:r.Items(list,128)){auto name=r.View().ReadString(Invoke(r,renderer,"get_name","System.String")).value_or("");for(const auto& rule:profiles.at(target.second).rules)if(name==rule.renderer)wanted[r.Value<int>(Invoke(r,renderer,"GetInstanceID","System.Int32"))]={renderer,target.first,&rule};}
  }
  CleanupBatch cleanup;for(auto it=entries_.begin();it!=entries_.end();){auto w=wanted.find(it->first);if(w!=wanted.end()&&w->second.renderer==it->second.renderer.Get(r)&&Invoke(r,w->second.renderer,"get_sharedMesh","UnityEngine.Mesh")==it->second.keep.Get(r)){++it;continue;}bool done=false;cleanup.Step([&]{Release(r,it->second);done=true;});if(done)it=entries_.erase(it);else ++it;}cleanup.Finish();error.clear();
  std::map<int,NativeMeshData> captured;
  auto native=[&](int id,const Wanted& w)->const NativeMeshData&{auto it=captured.find(id);if(it!=captured.end())return it->second;Object* mesh=entries_.contains(id)?entries_.at(id).original.Get(r):Invoke(r,w.renderer,"get_sharedMesh","UnityEngine.Mesh");auto data=ReadableMesh::Capture(r,mesh);Require(data.positions.size()==static_cast<std::size_t>(w.rule->vertexCount)&&data.triangles.size()==static_cast<std::size_t>(w.rule->indexCount),"Active outfit mesh differs from partition rule");return captured.emplace(id,std::move(data)).first->second;};
  for(const auto& [id,w]:wanted)if(!entries_.contains(id)){
   // Register the owner before allocating Unity resources, including partial parts.
   auto& e=entries_.try_emplace(id).first->second;e.renderer=Ref(r,w.renderer);auto* original=Invoke(r,w.renderer,"get_sharedMesh","UnityEngine.Mesh");e.original=Ref(r,original);const auto& rule=*w.rule;
   try{
    Require(r.Value<int>(Invoke(r,original,"get_subMeshCount","System.Int32"))==1,"Special outfit submesh layout differs");
    auto data=native(id,w);rule.edits.Apply(data);beforeSplit();e.keep=Ref(r,ReadableMesh::Create(r,original,data));Triangles(r,e.keep.Get(r),rule.keep.Resolve(data.triangles));
    auto* parent=Invoke(r,Invoke(r,w.renderer,"get_transform","UnityEngine.Transform"),"get_parent","UnityEngine.Transform");bool keep=false;
    std::vector<NativeMeshData> partData;partData.reserve(rule.parts.size());
    for(const auto& spec:rule.parts){auto& p=e.parts.emplace_back();partData.push_back(spec.nativeBase?native(id,w):data);auto& part=partData.back();spec.edits.Apply(part);
     p.mesh=Ref(r,ReadableMesh::Create(r,original,part,spec.normalOffset));Triangles(r,p.mesh.Get(r),spec.faces.Resolve(data.triangles));
     auto* clone=r.Invoke(r.Method("UnityEngine.Object","Instantiate","UnityEngine.Object",{"UnityEngine.Object","UnityEngine.Transform","System.Boolean"},true),nullptr,{w.renderer,parent,&keep});p.renderer=Ref(r,clone);p.go=Ref(r,Invoke(r,clone,"get_gameObject","UnityEngine.GameObject"));
     Invoke(r,p.go.Get(r),"set_name","System.Void",{"System.String"},{r.String(spec.renderer)});Invoke(r,clone,"set_sharedMesh","System.Void",{"UnityEngine.Mesh"},{p.mesh.Get(r)});
     if(!spec.rigidBone.empty())Rigid(r,p,w.avatar,w.renderer,spec);else p.blendShapes=static_cast<int>(part.frames.size());
    }
    if(!rule.bones.empty()){e.originalBones=Ref(r,Invoke(r,w.renderer,"get_bones","UnityEngine.Transform[]"));Invoke(r,w.renderer,"set_bones","System.Void",{"UnityEngine.Transform[]"},{Palette(r,w.avatar,rule.bones)});}
    Invoke(r,w.renderer,"set_sharedMesh","System.Void",{"UnityEngine.Mesh"},{e.keep.Get(r)});
    auto skin=std::find_if(wanted.begin(),wanted.end(),[&](const auto& row){return row.second.avatar==w.avatar&&row.second.rule->renderer=="mesh_cloth";});
    if(rule.fitting||std::any_of(rule.parts.begin(),rule.parts.end(),[](const auto& part){return part.fitting.has_value();})){
     Require(skin!=wanted.end(),"Torso contact skin unavailable");auto body=native(skin->first,skin->second);skin->second.rule->edits.Apply(body);
     if(rule.fitting)e.contacts.push_back(BuildContact(r,w.renderer,e.keep.Get(r),skin->second.renderer,data,body,*rule.fitting));
     for(std::size_t i=0;i<e.parts.size();++i)if(rule.parts[i].fitting)e.contacts.push_back(BuildContact(r,e.parts[i].renderer.Get(r),e.parts[i].mesh.Get(r),skin->second.renderer,partData[i],body,*rule.parts[i].fitting));
    }
   }catch(const std::exception& ex){error=ex.what();try{Release(r,e);entries_.erase(id);}catch(...){error+="; partial partition cleanup pending";}if(log)log("Mesh partition: "+error);throw;}
  }
 }
 void AfterPose(Runtime& r){
  // Production pose synchronization only. No periodic BakeMesh/get_vertices probe.
  for(auto& [id,e]:entries_)if(Alive(r,e.renderer.Get(r)))for(auto& p:e.parts)if(!p.head&&Alive(r,p.renderer.Get(r)))for(int index=0;index<p.blendShapes;++index){float weight=r.Value<float>(Invoke(r,e.renderer.Get(r),"GetBlendShapeWeight","System.Single",{"System.Int32"},{&index}));Invoke(r,p.renderer.Get(r),"SetBlendShapeWeight","System.Void",{"System.Int32","System.Single"},{&index,&weight});}
  std::map<Object*,Matrix> world;for(auto& [id,e]:entries_)for(auto& contact:e.contacts)try{ContactPose(r,contact,world);}catch(const std::exception& ex){error=ex.what();}
 }
};
}
