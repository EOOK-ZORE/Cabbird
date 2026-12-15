#pragma once
#include "readable_mesh.hpp"
#include <optional>

namespace special_dorm {
inline Vec3 ProfileVector(const Json& v){Require(v.is_array()&&v.size()==3,"Invalid profile vector");return {v.at(0),v.at(1),v.at(2)};}
struct SurfaceReference {Vec3 position,normal;std::map<std::string,float> weights;};
struct GarmentHelper {
 std::string bone,kind;Vec3 scale,proxy;std::map<std::string,float> weights;
 std::vector<std::array<SurfaceReference,3>> surfaces;std::vector<Vec3> contactProxies;
 std::optional<bool> free;bool frontPanel{},preserveRestGap{};
 struct Dynamics{float stiffness{},damping{},maxOffset{},waistFollow{};};std::optional<Dynamics> dynamics;
};
struct GarmentProfile {
 std::map<std::string,std::string> aliases;
 std::map<std::string,std::vector<std::string>> candidates;
 std::vector<GarmentHelper> helpers;
 struct Capsule{std::string start,end;float radius;};std::vector<Capsule> capsules;
 struct SoleAlignment{std::string sourceRenderer,targetRenderer;};std::optional<SoleAlignment> soleAlignment;
 bool externalMotion{true};
 static GarmentProfile Parse(const Json& j){GarmentProfile p;
  if(j.contains("boneAliases"))p.aliases=j.at("boneAliases").get<decltype(p.aliases)>();
  if(j.contains("anchorCandidates"))p.candidates=j.at("anchorCandidates").get<decltype(p.candidates)>();
  p.externalMotion=j.value("externalMotion",true);
  if(j.contains("soleAlignment")){const auto& a=j.at("soleAlignment");p.soleAlignment=SoleAlignment{a.at("sourceRenderer"),a.at("targetRenderer")};}
  for(const auto& h:j.at("helpers")){GarmentHelper g;g.bone=h.at("bone");g.kind=h.at("kind");g.scale=ProfileVector(h.at("scale"));g.weights=h.at("weights").get<decltype(g.weights)>();
   if(h.contains("free"))g.free=h.at("free").get<bool>();g.frontPanel=h.value("frontPanel",false);g.preserveRestGap=h.value("preserveRestGap",false);
   if(h.contains("dynamics")){const auto& d=h.at("dynamics");g.dynamics=GarmentHelper::Dynamics{d.at("stiffness"),d.at("damping"),d.at("maxOffset"),d.at("waistFollow")};}
   if(h.contains("surfaces")){g.proxy=ProfileVector(h.at("proxyLocal"));for(const auto& s:h.at("surfaces")){std::array<SurfaceReference,3> surface;Require(s.at("vertices").size()==3,"Invalid garment surface reference");for(int i=0;i<3;++i){const auto& v=s.at("vertices").at(i);surface[i]={ProfileVector(v.at("position")),ProfileVector(v.at("normal")),v.at("weights").get<std::map<std::string,float>>()};}g.surfaces.push_back(std::move(surface));}}
   if(h.contains("contactProxies"))for(const auto& point:h.at("contactProxies"))g.contactProxies.push_back(ProfileVector(point));
   p.helpers.push_back(std::move(g));
  }
  if(j.contains("armCapsules"))for(const auto& c:j.at("armCapsules"))p.capsules.push_back({c.at("start"),c.at("end"),c.at("radius")});return p;
 }
};
struct MeshEdits {
 struct Delta{int index{};std::array<float,4> values{};};
 std::vector<Delta> positions,normals,tangents,colors;
 struct Skin{int index{};MeshBoneWeight value;};std::vector<Skin> skin;
 std::vector<std::array<float,16>> bindposes;
 struct Shape{int frame{},index{};Vec3 position,normal,tangent;};std::vector<Shape> shapes;
 struct Added{std::size_t source{};Vec3 position,normal;std::array<float,4> tangent{},color{};std::vector<std::array<float,4>> uv;MeshBoneWeight skin;};std::vector<Added> added;
 static MeshBoneWeight Weight(const Json& w,const Json& i){MeshBoneWeight value;for(int k=0;k<4;++k){value.weights[k]=w.at(k);value.indices[k]=i.at(k);}return value;}
 static MeshEdits Parse(const Json& j){MeshEdits e;
  auto deltas=[&](const char* key,std::vector<Delta>& out,int size){if(j.contains(key))for(const auto& v:j.at(key)){Require(v.size()==static_cast<std::size_t>(size+1),"Invalid sparse mesh delta");Delta d;d.index=v.at(0);for(int i=0;i<size;++i)d.values[i]=v.at(i+1);out.push_back(d);}};
  deltas("vertices",e.positions,3);deltas("normals",e.normals,3);deltas("tangents",e.tangents,4);deltas("colors",e.colors,4);
  if(j.contains("skin"))for(const auto& s:j.at("skin"))e.skin.push_back({s.at(0),Weight(s.at(1),s.at(2))});
  if(j.contains("bindposeAppend"))e.bindposes=j.at("bindposeAppend").get<decltype(e.bindposes)>();
  if(j.contains("frames"))for(const auto& f:j.at("frames"))for(const auto& d:f.at(1)){Require(d.size()==10,"Invalid sparse blend-shape delta");e.shapes.push_back({f.at(0),d.at(0),{d.at(1),d.at(2),d.at(3)},{d.at(4),d.at(5),d.at(6)},{d.at(7),d.at(8),d.at(9)}});}
  if(j.contains("append"))for(const auto& a:j.at("append")){Added v;v.source=a.at("source");v.position=ProfileVector(a.at("positionDelta"));if(a.contains("normals"))v.normal=ProfileVector(a.at("normals"));if(a.contains("tangents"))v.tangent=a.at("tangents").get<std::array<float,4>>();if(a.contains("colors"))v.color=a.at("colors").get<std::array<float,4>>();for(const auto& u:a.at("uv")){Require(u.size()<=4,"Invalid patch UV dimensions");std::array<float,4> uv{};for(std::size_t i=0;i<u.size();++i)uv[i]=u.at(i);v.uv.push_back(uv);}v.skin=Weight(a.at("weights"),a.at("indices"));e.added.push_back(std::move(v));}
  return e;
 }
 void Apply(NativeMeshData& d)const{
  auto delta3=[](std::vector<Vec3>& dest,const std::vector<Delta>& rows){for(const auto& v:rows){Require(v.index>=0&&static_cast<std::size_t>(v.index)<dest.size(),"Sparse mesh delta index differs");auto& p=dest[v.index];p.x+=v.values[0];p.y+=v.values[1];p.z+=v.values[2];}};
  auto delta4=[](std::vector<std::array<float,4>>& dest,const std::vector<Delta>& rows){for(const auto& v:rows){Require(v.index>=0&&static_cast<std::size_t>(v.index)<dest.size(),"Sparse mesh channel index differs");for(int k=0;k<4;++k)dest[v.index][k]+=v.values[k];}};
  delta3(d.positions,positions);delta3(d.normals,normals);delta4(d.tangents,tangents);delta4(d.colors,colors);
  for(const auto& s:skin){Require(s.index>=0&&static_cast<std::size_t>(s.index)<d.weights.size(),"Sparse skin index differs");d.weights[s.index]=s.value;}
  d.bindposes.insert(d.bindposes.end(),bindposes.begin(),bindposes.end());
  for(const auto& s:shapes){Require(s.frame>=0&&static_cast<std::size_t>(s.frame)<d.frames.size(),"Sparse blend-shape frame differs");auto& f=d.frames[s.frame];auto it=std::find(f.indices.begin(),f.indices.end(),s.index);std::size_t i=static_cast<std::size_t>(it-f.indices.begin());if(it==f.indices.end()){f.indices.push_back(s.index);f.positions.push_back({});f.normals.push_back({});f.tangents.push_back({});}auto add=[](Vec3& a,Vec3 b){a.x+=b.x;a.y+=b.y;a.z+=b.z;};add(f.positions[i],s.position);add(f.normals[i],s.normal);add(f.tangents[i],s.tangent);}
  const auto nativeCount=d.positions.size();for(const auto& a:added){Require(a.source<nativeCount&&a.uv.size()==d.uv.size(),"Generated patch reference differs");auto v=d.positions[a.source];d.positions.push_back({v.x+a.position.x,v.y+a.position.y,v.z+a.position.z});auto n=d.normals[a.source];d.normals.push_back({n.x+a.normal.x,n.y+a.normal.y,n.z+a.normal.z});if(!d.tangents.empty()){auto t=d.tangents[a.source];for(int k=0;k<4;++k)t[k]+=a.tangent[k];d.tangents.push_back(t);}if(!d.colors.empty()){auto c=d.colors[a.source];for(int k=0;k<4;++k)c[k]+=a.color[k];d.colors.push_back(c);}for(std::size_t i=0;i<a.uv.size();++i)d.uv[i].values.push_back(a.uv[i]);d.weights.push_back(a.skin);}
 }
};
struct FacePlan {
 bool complement{};std::vector<int> faces,extra;
 static FacePlan Parse(const Json& j){FacePlan p;p.complement=j.contains("exclude");p.faces=j.at(p.complement?"exclude":"faces").get<std::vector<int>>();p.extra=j.at("extra").get<std::vector<int>>();return p;}
 std::vector<int> Resolve(const std::vector<int>& native)const{Require(native.size()%3==0&&extra.size()%3==0,"Invalid native triangle count");std::vector<int> result;
  if(complement){std::vector<bool> excluded(native.size()/3);for(int i:faces){Require(i>=0&&static_cast<std::size_t>(i)<excluded.size(),"Partition face reference differs");excluded[i]=true;}for(std::size_t i=0;i<excluded.size();++i)if(!excluded[i])result.insert(result.end(),native.begin()+static_cast<std::ptrdiff_t>(i*3),native.begin()+static_cast<std::ptrdiff_t>(i*3+3));}
  else for(int i:faces){Require(i>=0&&static_cast<std::size_t>(i)<native.size()/3,"Partition face reference differs");auto start=native.begin()+static_cast<std::ptrdiff_t>(i*3);result.insert(result.end(),start,start+3);}
  result.insert(result.end(),extra.begin(),extra.end());return result;
 }
};
struct FittingRule {
 std::vector<int> indices;std::vector<std::array<int,3>> triangles;std::vector<std::array<float,3>> barycentric;bool decoration{};
 static FittingRule Parse(const Json& j){FittingRule f{j.at("indices").get<std::vector<int>>(),j.at("skinTriangles").get<std::vector<std::array<int,3>>>(),j.at("barycentric").get<std::vector<std::array<float,3>>>(),j.value("decoration",false)};Require(f.indices.size()==f.triangles.size()&&f.indices.size()==f.barycentric.size(),"Contact reference lengths differ");return f;}
};
struct PartitionPart {
 std::string renderer,rigidBone;FacePlan faces;MeshEdits edits;bool nativeBase{};float normalOffset{};std::array<float,16> rigidBind{};Vec3 clearance;std::optional<FittingRule> fitting;
};
struct PartitionRule {
 std::string renderer;int vertexCount{},indexCount{};FacePlan keep;MeshEdits edits;std::vector<std::string> bones;std::vector<PartitionPart> parts;std::optional<FittingRule> fitting;
};
struct PartitionProfile {
 std::vector<PartitionRule> rules;
 static PartitionProfile Parse(const Json& j){PartitionProfile p;for(const auto& r:j.at("rules")){PartitionRule rule;rule.renderer=r.at("sourceRenderer");rule.vertexCount=r.at("vertexCount");rule.indexCount=r.at("indexCount");rule.keep=FacePlan::Parse(r.at("keep"));rule.edits=MeshEdits::Parse(r.at("edits"));if(r.contains("boneNames"))rule.bones=r.at("boneNames").get<std::vector<std::string>>();if(r.contains("fitting"))rule.fitting=FittingRule::Parse(r.at("fitting"));
   for(const auto& s:r.at("parts")){PartitionPart part;part.renderer=s.at("renderer");part.faces=FacePlan::Parse(s.at("indices"));if(s.contains("edits"))part.edits=MeshEdits::Parse(s.at("edits"));part.nativeBase=s.value("nativeBase",false);part.normalOffset=s.value("normalOffset",0.f);if(s.contains("rigidBone")){part.rigidBone=s.at("rigidBone");part.rigidBind=s.at("rigidBindpose").get<std::array<float,16>>();if(s.contains("rigidClearance"))part.clearance=ProfileVector(s.at("rigidClearance"));}if(s.contains("fitting"))part.fitting=FittingRule::Parse(s.at("fitting"));rule.parts.push_back(std::move(part));}
   p.rules.push_back(std::move(rule));}return p;
 }
};
struct SkinProfile {
 int unit{};std::array<float,3> tone{};std::vector<std::array<float,10>> triangles;std::vector<std::array<float,2>> samples;
 static SkinProfile Parse(const Json& j){SkinProfile p;p.unit=j.at("unit");p.tone=j.at("tone").get<std::array<float,3>>();p.samples=j.at("skinSamples").get<std::vector<std::array<float,2>>>();
  for(const auto& t:j.at("triangles")){Require(t.size()==6||t.size()==9||t.size()==10,"Invalid tone mask triangle");std::array<float,10> row{};row[6]=row[7]=row[8]=1;for(std::size_t i=0;i<t.size();++i)row[i]=t.at(i);Require(row[9]==0||row[9]==1,"Tone mask group must be 0 or 1");p.triangles.push_back(row);}return p;
 }
};
}
