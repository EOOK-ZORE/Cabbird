#pragma once
#include "runtime_helpers.hpp"
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <span>

namespace special_dorm {
struct MeshBoneWeight {float weights[4]{};int indices[4]{};};
struct MeshFrame {std::string name;float weight{};std::vector<int> indices;std::vector<Vec3> positions,normals,tangents;};
struct MeshUv {int channel{},dimension{};std::vector<std::array<float,4>> values;};
// Temporary activation data, obtained from the current client's public GPU buffers.
// Never serialized or kept in a nlohmann::json DOM.
struct NativeMeshData {
 std::vector<Vec3> positions,normals;
 std::vector<std::array<float,4>> tangents,colors;
 std::vector<MeshUv> uv;
 std::vector<MeshBoneWeight> weights;
 std::vector<std::array<float,16>> bindposes;
 std::vector<MeshFrame> frames;
 std::vector<int> triangles;
};
class ReadableMesh {
 static std::vector<std::uint8_t> Gpu(Runtime& r,Object* buffer){
  Require(buffer,"Native mesh GPU buffer is unavailable");
  try{
   int count=r.Value<int>(Invoke(r,buffer,"get_count","System.Int32")),stride=r.Value<int>(Invoke(r,buffer,"get_stride","System.Int32"));
   Require(count>0&&stride>0&&std::uint64_t(count)*stride<=64*1024*1024,"Unexpected native mesh GPU buffer size");
   int length=count*stride,zero=0;auto* bytes=r.Array(r.Class("System.Byte"),static_cast<std::size_t>(length));
   Invoke(r,buffer,"GetData","System.Void",{"System.Array"},{bytes});
   std::vector<std::uint8_t> result(static_cast<std::size_t>(length));auto address=reinterpret_cast<std::intptr_t>(result.data());
   r.Invoke(r.Method("System.Runtime.InteropServices.Marshal","Copy","System.Void",{"System.Byte[]","System.Int32","System.IntPtr","System.Int32"},true),nullptr,{bytes,&zero,&address,&length});
   Invoke(r,buffer,"Dispose","System.Void");return result;
  }catch(...){auto failure=std::current_exception();try{Invoke(r,buffer,"Dispose","System.Void");}catch(...){}std::rethrow_exception(failure);}
 }
 template<class T> static T Read(std::span<const std::uint8_t> bytes,std::size_t offset){Require(offset<=bytes.size()&&sizeof(T)<=bytes.size()-offset,"Native mesh channel exceeds its buffer");T value;std::memcpy(&value,bytes.data()+offset,sizeof(T));return value;}
 static float Half(std::uint16_t h){
  const float sign=(h&0x8000)?-1.f:1.f;const unsigned e=(h>>10)&31,m=h&1023;
  Require(e!=31,"Non-finite native mesh half float");
  return sign*std::ldexp(e?1.f+float(m)/1024.f:float(m)/1024.f,e?int(e)-15:-14);
 }
 static float Component(std::span<const std::uint8_t> b,std::size_t offset,int format){
  // Unity's public VertexAttributeFormat enum, not a game-specific memory layout.
  switch(format){case 0:return Read<float>(b,offset);case 1:return Half(Read<std::uint16_t>(b,offset));case 2:return Read<std::uint8_t>(b,offset)/255.f;
   case 4:return Read<std::uint16_t>(b,offset)/65535.f;case 6:return float(Read<std::uint8_t>(b,offset));case 8:return float(Read<std::uint16_t>(b,offset));case 10:return float(Read<std::uint32_t>(b,offset));default:Require(false,"Unsupported native vertex attribute format");return 0;}
 }
 static int Width(int format){switch(format){case 0:case 10:return 4;case 1:case 4:case 8:return 2;case 2:case 6:return 1;default:Require(false,"Unsupported native vertex attribute format");return 0;}}
 static void BoneLayout(Runtime& r){
  for(auto [name,expected]:std::array<std::pair<const char*,std::intptr_t>,2>{{{"m_Weight0",0},{"m_BoneIndex0",16}}}){
   auto* field=r.String(name);auto actual=r.Value<std::intptr_t>(r.Invoke(r.Method("System.Runtime.InteropServices.Marshal","OffsetOf","System.IntPtr",{"System.Type","System.String"},true),nullptr,{r.SystemType("UnityEngine.BoneWeight"),field}),"System.IntPtr");
   Require(actual==expected,"Unity BoneWeight field layout differs");
  }
 }
public:
 static Object* Buffer(Runtime& r,const std::string& type,std::size_t count,const void* bytes,std::size_t stride){
  auto* cls=r.Class(type);std::uint32_t alignment{};Require(r.Api().il2cpp_class_value_size(cls,&alignment)==static_cast<int>(stride),"Unity mesh value layout differs: "+type);
  auto* array=r.Array(cls,count);if(!count)return array;
  ManagedRef pin(r,array,true);int zero=0;
  auto address=r.Value<std::intptr_t>(r.Invoke(r.Method("System.Runtime.InteropServices.Marshal","UnsafeAddrOfPinnedArrayElement","System.IntPtr",{"System.Array","System.Int32"},true),nullptr,{array,&zero}),"System.IntPtr");
  Require(address,"Managed mesh buffer pin failed");std::memcpy(reinterpret_cast<void*>(address),bytes,count*stride);return array;
 }
 struct PositionBuffer {
  ManagedRef array;std::intptr_t address{};std::size_t count{};
  void Initialize(Runtime& r,std::size_t size){
   std::uint32_t alignment{};Require(r.Api().il2cpp_class_value_size(r.Class("UnityEngine.Vector3"),&alignment)==sizeof(Vec3),"Unity Vector3 layout differs");
   auto* value=r.Array(r.Class("UnityEngine.Vector3"),size);array=ManagedRef(r,value,true);int zero=0;
   address=r.Value<std::intptr_t>(r.Invoke(r.Method("System.Runtime.InteropServices.Marshal","UnsafeAddrOfPinnedArrayElement","System.IntPtr",{"System.Array","System.Int32"},true),nullptr,{value,&zero}),"System.IntPtr");
   Require(address,"Contact position buffer unavailable");count=size;
  }
  void Upload(Runtime& r,Object* mesh,std::span<const Vec3> positions){Require(positions.size()==count,"Contact vertex count changed");std::memcpy(reinterpret_cast<void*>(address),positions.data(),count*sizeof(Vec3));Invoke(r,mesh,"set_vertices","System.Void",{"UnityEngine.Vector3[]"},{array.Get(r)});}
 };
 static NativeMeshData Capture(Runtime& r,Object* mesh){
  NativeMeshData d;int count=r.Value<int>(Invoke(r,mesh,"get_vertexCount","System.Int32"));Require(count>0&&count<=200000,"Unsupported native mesh vertex count");
  std::map<int,std::vector<std::uint8_t>> streams;
  const char* attributes[]{"Position","Normal","Tangent","Color","TexCoord0","TexCoord1","TexCoord2","TexCoord3","TexCoord4","TexCoord5","TexCoord6","TexCoord7","BlendWeight","BlendIndices"};
  for(int channel=0;channel<14;++channel){int attr=r.Enum("UnityEngine.Rendering.VertexAttribute",attributes[channel]);
   if(!r.Value<bool>(Invoke(r,mesh,"HasVertexAttribute","System.Boolean",{"UnityEngine.Rendering.VertexAttribute"},{&attr})))continue;
   int dimension=r.Value<int>(Invoke(r,mesh,"GetVertexAttributeDimension","System.Int32",{"UnityEngine.Rendering.VertexAttribute"},{&attr}));
   int format=r.Value<int>(Invoke(r,mesh,"GetVertexAttributeFormat","UnityEngine.Rendering.VertexAttributeFormat",{"UnityEngine.Rendering.VertexAttribute"},{&attr}));
   int stream=r.Value<int>(Invoke(r,mesh,"GetVertexAttributeStream","System.Int32",{"UnityEngine.Rendering.VertexAttribute"},{&attr}));
   int offset=r.Value<int>(Invoke(r,mesh,"GetVertexAttributeOffset","System.Int32",{"UnityEngine.Rendering.VertexAttribute"},{&attr}));
   int stride=r.Value<int>(Invoke(r,mesh,"GetVertexBufferStride","System.Int32",{"System.Int32"},{&stream}));
   Require(dimension>0&&dimension<=4&&offset>=0&&stride>0&&offset+dimension*Width(format)<=stride,"Native vertex channel descriptor differs");
   if(!streams.contains(stream))streams.emplace(stream,Gpu(r,Invoke(r,mesh,"GetVertexBuffer","UnityEngine.GraphicsBuffer",{"System.Int32"},{&stream})));
   const auto& bytes=streams.at(stream);std::vector<std::array<float,4>> values(static_cast<std::size_t>(count));
   for(int i=0;i<count;++i)for(int k=0;k<dimension;++k){float v=Component(bytes,static_cast<std::size_t>(i)*stride+offset+k*Width(format),format);Require(std::isfinite(v),"Non-finite native vertex");values[i][k]=v;}
   if(channel==0||channel==1){Require(dimension==3,"Native position/normal channel differs");auto& out=channel==0?d.positions:d.normals;out.reserve(values.size());for(auto v:values)out.push_back({v[0],v[1],v[2]});}
   else if(channel==2)d.tangents=std::move(values);else if(channel==3)d.colors=std::move(values);
   else if(channel<12)d.uv.push_back({channel-4,dimension,std::move(values)});
   else {Require(dimension==4,"Native mesh must use four skin influences");d.weights.resize(values.size());for(std::size_t i=0;i<values.size();++i)for(int k=0;k<4;++k){if(channel==12)d.weights[i].weights[k]=values[i][k];else {Require(values[i][k]>=0&&values[i][k]<2048,"Native bone index differs");d.weights[i].indices[k]=static_cast<int>(values[i][k]);}}}
  }
  Require(d.positions.size()==static_cast<std::size_t>(count)&&d.normals.size()==d.positions.size()&&d.weights.size()==d.positions.size(),"Native mesh channels are incomplete");
  for(auto& w:d.weights){float total=0;for(float v:w.weights)total+=v;Require(total>0,"Native mesh has no skin weights");for(float& v:w.weights)v/=total;}
  for(auto* value:r.Items(Invoke(r,mesh,"get_bindposes","UnityEngine.Matrix4x4[]"),2048))d.bindposes.push_back(r.Value<std::array<float,16>>(value,"UnityEngine.Matrix4x4"));
  auto indexBytes=Gpu(r,Invoke(r,mesh,"GetIndexBuffer","UnityEngine.GraphicsBuffer"));int fmt=r.Value<int>(Invoke(r,mesh,"get_indexFormat","UnityEngine.Rendering.IndexFormat"));
  Require(fmt==0||fmt==1,"Native index format differs");int width=fmt==0?2:4;Require(indexBytes.size()%width==0,"Native index buffer is misaligned");
  int submesh=0;auto indexCount=r.Value<std::uint32_t>(Invoke(r,mesh,"GetIndexCount","System.UInt32",{"System.Int32"},{&submesh}));Require(static_cast<std::size_t>(indexCount)<=indexBytes.size()/static_cast<std::size_t>(width),"Native index count exceeds GPU buffer");
  for(std::size_t i=0;i<static_cast<std::size_t>(indexCount)*static_cast<std::size_t>(width);i+=width){auto v=fmt==0?std::uint32_t(Read<std::uint16_t>(indexBytes,i)):Read<std::uint32_t>(indexBytes,i);Require(v<static_cast<std::uint32_t>(count),"Native mesh index exceeds vertex count");d.triangles.push_back(static_cast<int>(v));}
  int shapes=r.Value<int>(Invoke(r,mesh,"get_blendShapeCount","System.Int32"));
  if(shapes){int layout=r.Enum("UnityEngine.Rendering.BlendShapeBufferLayout","PerShape");auto bytes=Gpu(r,Invoke(r,mesh,"GetBlendShapeBuffer","UnityEngine.GraphicsBuffer",{"UnityEngine.Rendering.BlendShapeBufferLayout"},{&layout}));
   for(int i=0;i<shapes;++i){Require(r.Value<int>(Invoke(r,mesh,"GetBlendShapeFrameCount","System.Int32",{"System.Int32"},{&i}))==1,"Multi-frame native blend shape requires adaptation");int frame=0;
    MeshFrame f;f.name=r.View().ReadString(Invoke(r,mesh,"GetBlendShapeName","System.String",{"System.Int32"},{&i})).value_or("");f.weight=r.Value<float>(Invoke(r,mesh,"GetBlendShapeFrameWeight","System.Single",{"System.Int32","System.Int32"},{&i,&frame}));
    struct Range{std::uint32_t first,last;};auto range=r.Value<Range>(Invoke(r,mesh,"GetBlendShapeBufferRange","UnityEngine.BlendShapeBufferRange",{"System.Int32"},{&i}),"UnityEngine.BlendShapeBufferRange");
    Require(range.last==std::numeric_limits<std::uint32_t>::max()||range.first>range.last||range.last<bytes.size()/40,"Native blend-shape range exceeds GPU buffer");
    if(range.last!=std::numeric_limits<std::uint32_t>::max()&&range.first<=range.last)for(std::size_t j=range.first;j<=range.last;++j){std::size_t p=j*40;auto index=Read<std::uint32_t>(bytes,p);Require(index<static_cast<std::uint32_t>(count),"Native blend-shape index differs");f.indices.push_back(static_cast<int>(index));f.positions.push_back(Read<Vec3>(bytes,p+4));f.normals.push_back(Read<Vec3>(bytes,p+16));f.tangents.push_back(Read<Vec3>(bytes,p+28));}
    d.frames.push_back(std::move(f));
   }
  }
  return d;
 }
 static Object* RigidWeights(Runtime& r,std::size_t count){BoneLayout(r);std::vector<MeshBoneWeight> values(count);for(auto& value:values)value.weights[0]=1;return Buffer(r,"UnityEngine.BoneWeight",count,values.data(),sizeof(MeshBoneWeight));}
 static Object* Create(Runtime& r,Object* original,const NativeMeshData& data,float normalOffset=0){
  auto* mesh=r.New("UnityEngine.Mesh");try{
   auto positions=data.positions;Require(!positions.empty(),"Native mesh vertices unavailable");int count=static_cast<int>(positions.size());
   if(count>65535){auto format=r.Enum("UnityEngine.Rendering.IndexFormat","UInt32");Invoke(r,mesh,"set_indexFormat","System.Void",{"UnityEngine.Rendering.IndexFormat"},{&format});}
   if(normalOffset!=0)for(std::size_t i=0;i<positions.size();++i){positions[i].x+=normalOffset*data.normals[i].x;positions[i].y+=normalOffset*data.normals[i].y;positions[i].z+=normalOffset*data.normals[i].z;}
   Invoke(r,mesh,"set_vertices","System.Void",{"UnityEngine.Vector3[]"},{Buffer(r,"UnityEngine.Vector3",positions.size(),positions.data(),sizeof(Vec3))});
   Invoke(r,mesh,"set_normals","System.Void",{"UnityEngine.Vector3[]"},{Buffer(r,"UnityEngine.Vector3",data.normals.size(),data.normals.data(),sizeof(Vec3))});
   if(!data.tangents.empty())Invoke(r,mesh,"set_tangents","System.Void",{"UnityEngine.Vector4[]"},{Buffer(r,"UnityEngine.Vector4",data.tangents.size(),data.tangents.data(),16)});
   if(!data.colors.empty())Invoke(r,mesh,"set_colors","System.Void",{"UnityEngine.Color[]"},{Buffer(r,"UnityEngine.Color",data.colors.size(),data.colors.data(),16)});
   for(const auto& uv:data.uv){std::vector<float> values;values.reserve(uv.values.size()*static_cast<std::size_t>(uv.dimension));for(auto v:uv.values)values.insert(values.end(),v.begin(),v.begin()+uv.dimension);auto type="UnityEngine.Vector"+std::to_string(uv.dimension);int channel=uv.channel;r.Invoke(r.Method("UnityEngine.Mesh","SetUVs","System.Void",{"System.Int32",type+"[]"}),mesh,{&channel,Buffer(r,type,uv.values.size(),values.data(),sizeof(float)*static_cast<std::size_t>(uv.dimension))});}
   Invoke(r,mesh,"set_bindposes","System.Void",{"UnityEngine.Matrix4x4[]"},{Buffer(r,"UnityEngine.Matrix4x4",data.bindposes.size(),data.bindposes.data(),64)});BoneLayout(r);
   Invoke(r,mesh,"set_boneWeights","System.Void",{"UnityEngine.BoneWeight[]"},{Buffer(r,"UnityEngine.BoneWeight",data.weights.size(),data.weights.data(),sizeof(MeshBoneWeight))});
   for(const auto& f:data.frames){std::array<std::vector<Vec3>,3> deltas;for(auto& d:deltas)d.resize(positions.size());for(std::size_t i=0;i<f.indices.size();++i){auto index=static_cast<std::size_t>(f.indices[i]);Require(index<positions.size(),"Native blend-shape index differs");deltas[0][index]=f.positions[i];deltas[1][index]=f.normals[i];deltas[2][index]=f.tangents[i];}float weight=f.weight;
    Invoke(r,mesh,"AddBlendShapeFrame","System.Void",{"System.String","System.Single","UnityEngine.Vector3[]","UnityEngine.Vector3[]","UnityEngine.Vector3[]"},{r.String(f.name),&weight,Buffer(r,"UnityEngine.Vector3",positions.size(),deltas[0].data(),12),Buffer(r,"UnityEngine.Vector3",positions.size(),deltas[1].data(),12),Buffer(r,"UnityEngine.Vector3",positions.size(),deltas[2].data(),12)});
   }
   auto* bounds=Invoke(r,original,"get_bounds","UnityEngine.Bounds");Invoke(r,mesh,"set_bounds","System.Void",{"UnityEngine.Bounds"},{r.Api().v1.il2cpp_object_unbox(bounds)});Invoke(r,mesh,"MarkDynamic","System.Void");return mesh;
  }catch(...){auto failure=std::current_exception();try{r.Invoke(r.Method("UnityEngine.Object","Destroy","System.Void",{"UnityEngine.Object"},true),nullptr,{mesh});}catch(...){}std::rethrow_exception(failure);}
 }
};
}
