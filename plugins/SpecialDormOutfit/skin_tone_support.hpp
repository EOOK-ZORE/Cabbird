#pragma once
#include "runtime_helpers.hpp"
#include "outfit_profiles.hpp"
#include <cmath>
#include <algorithm>
#include <array>
#include <cstdint>
namespace special_dorm {
// Private renderer material + texture copies. Never edits a shared source asset.
class SkinToneSupport {
    using Ref=ManagedRef;
    struct Entry{
        Ref renderer,original,material,texture,block,originalTexture;
        std::string property;int propertyId{},fadeAlphaId{},fadeClipId{},width{},height{};
        std::vector<std::uint8_t> pixels;std::array<std::vector<std::uint8_t>,2> masks;
        std::array<float,3> tone{};std::uint8_t skinClass{255};std::array<float,2> opacity{{-1,-1}};
    };
    std::map<int,Entry> entries_;
    static void Destroy(Runtime& r,Object* o){if(Alive(r,o))r.Invoke(r.Method("UnityEngine.Object","Destroy","System.Void",{"UnityEngine.Object"},true),nullptr,{o});}
    static void Release(Runtime& r,Entry& e){
        CleanupBatch cleanup;bool materialDetached=false,textureDetached=false;
        cleanup.Step([&]{auto* renderer=e.renderer.Get(r);
            if(Alive(r,renderer)&&Invoke(r,renderer,"get_sharedMaterial","UnityEngine.Material")==e.material.Get(r))
                Invoke(r,renderer,"set_sharedMaterial","System.Void",{"UnityEngine.Material"},{e.original.Get(r)});
            materialDetached=true;
        });
        cleanup.Step([&]{auto* renderer=e.renderer.Get(r);if(Alive(r,renderer)&&e.block&&e.originalTexture){
            auto* block=e.block.Get(r);Invoke(r,renderer,"GetPropertyBlock","System.Void",{"UnityEngine.MaterialPropertyBlock"},{block});
            Invoke(r,block,"SetTexture","System.Void",{"System.Int32","UnityEngine.Texture"},{&e.propertyId,e.originalTexture.Get(r)});
            Invoke(r,renderer,"SetPropertyBlock","System.Void",{"UnityEngine.MaterialPropertyBlock"},{block});
        }textureDetached=true;});
        cleanup.Step([&]{if(materialDetached)Destroy(r,e.material.Get(r));});cleanup.Step([&]{if(textureDetached)Destroy(r,e.texture.Get(r));});cleanup.Finish();
    }
    Object* Texture(Runtime& r,Object* source,Entry& e){
        auto width=r.Value<int>(Invoke(r,source,"get_width","System.Int32")),height=r.Value<int>(Invoke(r,source,"get_height","System.Int32"));
        Require(width>0&&height>0&&width<=8192&&height<=8192,"Unsupported source texture size");
        auto format=r.Enum("UnityEngine.TextureFormat","RGBA32");bool mip=false,linear=false;
        auto* copy=r.New("UnityEngine.Texture2D",false);e.texture=Ref(r,copy);
        r.Invoke(r.Method("UnityEngine.Texture2D",".ctor","System.Void",{"System.Int32","System.Int32","UnityEngine.TextureFormat","System.Boolean","System.Boolean"}),copy,{&width,&height,&format,&mip,&linear});
        Object* temporary{};auto* previous=r.Invoke(r.Method("UnityEngine.RenderTexture","get_active","UnityEngine.RenderTexture",{},true));
        try {
            int depth=0;auto rtFormat=r.Enum("UnityEngine.RenderTextureFormat","ARGB32");
            temporary=r.Invoke(r.Method("UnityEngine.RenderTexture","GetTemporary","UnityEngine.RenderTexture",{"System.Int32","System.Int32","System.Int32","UnityEngine.RenderTextureFormat"},true),nullptr,{&width,&height,&depth,&rtFormat});
            r.Invoke(r.Method("UnityEngine.Graphics","Blit","System.Void",{"UnityEngine.Texture","UnityEngine.RenderTexture"},true),nullptr,{source,temporary});
            auto* set=r.Method("UnityEngine.RenderTexture","set_active","System.Void",{"UnityEngine.RenderTexture"},true);
            r.Invoke(set,nullptr,{temporary});
            struct Rect{float x,y,width,height;} rect{0,0,float(width),float(height)};int zero=0;
            Invoke(r,copy,"ReadPixels","System.Void",{"UnityEngine.Rect","System.Int32","System.Int32","System.Boolean"},{&rect,&zero,&zero,&mip});
            r.Invoke(set,nullptr,{previous});
            r.Invoke(r.Method("UnityEngine.RenderTexture","ReleaseTemporary","System.Void",{"UnityEngine.RenderTexture"},true),nullptr,{temporary});temporary=nullptr;
            auto* raw=Invoke(r,copy,"GetRawTextureData","System.Byte[]");int length=width*height*4;
            Require(r.Api().v1.il2cpp_array_length(raw)==static_cast<std::size_t>(length),"Unexpected RGBA texture byte count");
            std::vector<std::uint8_t> pixels(length);auto address=reinterpret_cast<std::intptr_t>(pixels.data());
            r.Invoke(r.Method("System.Runtime.InteropServices.Marshal","Copy","System.Void",{"System.Byte[]","System.Int32","System.IntPtr","System.Int32"},true),nullptr,{raw,&zero,&address,&length});
            e.width=width;e.height=height;
            for(auto& mask:e.masks)mask.resize(static_cast<std::size_t>(width)*height);
            for(const auto& triangle:profile.triangles){
                const int group=static_cast<int>(triangle[9]);Require(group>=0&&group<2,"Tone mask group must be 0 or 1");auto& mask=e.masks[static_cast<std::size_t>(group)];
                float x[3],y[3];for(int i=0;i<3;++i){x[i]=triangle.at(i*2)*width;y[i]=triangle.at(i*2+1)*height;}
                const float determinant=(y[1]-y[2])*(x[0]-x[2])+(x[2]-x[1])*(y[0]-y[2]);if(std::abs(determinant)<1e-5f)continue;
                int x0=std::clamp(int(std::floor(std::min({x[0],x[1],x[2]})))-1,0,width-1),x1=std::clamp(int(std::ceil(std::max({x[0],x[1],x[2]})))+1,0,width-1);
                int y0=std::clamp(int(std::floor(std::min({y[0],y[1],y[2]})))-1,0,height-1),y1=std::clamp(int(std::ceil(std::max({y[0],y[1],y[2]})))+1,0,height-1);
                for(int yy=y0;yy<=y1;++yy)for(int xx=x0;xx<=x1;++xx){
                    float a=((y[1]-y[2])*(xx+.5f-x[2])+(x[2]-x[1])*(yy+.5f-y[2]))/determinant;
                    float b=((y[2]-y[0])*(xx+.5f-x[2])+(x[0]-x[2])*(yy+.5f-y[2]))/determinant;
                    if(a>=-.005f&&b>=-.005f&&a+b<=1.005f){
                        float alpha=a*triangle.at(6)+b*triangle.at(7)+(1-a-b)*triangle.at(8);
                        auto& old=mask[static_cast<std::size_t>(yy)*width+xx];old=std::max(old,static_cast<std::uint8_t>(std::clamp(alpha,0.f,1.f)*255));
                    }
                }
            }
            auto tone=profile.tone;
            std::array<std::vector<float>,3> samples;std::vector<std::uint8_t> classifications;
            for(const auto& uv:profile.samples){
                int x=std::clamp(int(uv.at(0)*width),0,width-1),y=std::clamp(int(uv.at(1)*height),0,height-1);
                auto* p=pixels.data()+(static_cast<std::size_t>(y)*width+x)*4;
                if(*std::min_element(p,p+3)>90){for(int c=0;c<3;++c)samples[c].push_back(p[c]/255.f);classifications.push_back(p[3]);}
            }
            for(int c=0;c<3;++c)if(!samples[c].empty()){
                auto& values=samples[c];auto mid=values.begin()+values.size()/2;std::nth_element(values.begin(),mid,values.end());tone[c]=*mid;
            }
            if(!classifications.empty()){auto middle=classifications.begin()+classifications.size()/2;std::nth_element(classifications.begin(),middle,classifications.end());e.skinClass=*middle;}
            e.tone=tone;e.pixels=std::move(pixels);
            return copy;
        }catch(...){
            auto failure=std::current_exception();CleanupBatch cleanup;
            cleanup.Step([&]{r.Invoke(r.Method("UnityEngine.RenderTexture","set_active","System.Void",{"UnityEngine.RenderTexture"},true),nullptr,{previous});});
            cleanup.Step([&]{if(temporary)r.Invoke(r.Method("UnityEngine.RenderTexture","ReleaseTemporary","System.Void",{"UnityEngine.RenderTexture"},true),nullptr,{temporary});});
            cleanup.Step([&]{Destroy(r,copy);});std::rethrow_exception(failure);
        }
    }
    static void Paint(Runtime& r,Entry& e,bool enabled){
        std::array<float,2> opacity{enabled?0.f:100.f,enabled?0.f:100.f};
        if(e.opacity==opacity)return;
        auto pixels=e.pixels;
        for(std::size_t i=0;i<e.masks[0].size();++i){
            float alpha=std::max(e.masks[0][i]*(1-opacity[0]/100.f),e.masks[1][i]*(1-opacity[1]/100.f))/255.f;
            if(alpha<=0)continue;
            // The albedo alpha encodes the native surface class (skin vs cloth), not transparency.
            if(alpha>.5f)pixels[i*4+3]=e.skinClass;
            for(int c=0;c<3;++c)pixels[i*4+c]=static_cast<std::uint8_t>(std::clamp(pixels[i*4+c]*(1-alpha)+e.tone[c]*255*alpha,0.f,255.f));
        }
        auto address=reinterpret_cast<std::intptr_t>(pixels.data());int length=static_cast<int>(pixels.size());bool no=false;
        Invoke(r,e.texture.Get(r),"LoadRawTextureData","System.Void",{"System.IntPtr","System.Int32"},{&address,&length});
        Invoke(r,e.texture.Get(r),"Apply","System.Void",{"System.Boolean","System.Boolean"},{&no,&no});e.opacity=opacity;
    }
public:
    SkinProfile profile;std::string error;
    std::size_t Count()const{return entries_.size();}
    void Refresh(Runtime& r){
        for(auto& [id,e]:entries_)try{
            auto* renderer=e.renderer.Get(r);if(!Alive(r,renderer))continue;auto* block=e.block.Get(r);
            Invoke(r,renderer,"GetPropertyBlock","System.Void",{"UnityEngine.MaterialPropertyBlock"},{block});
            Invoke(r,block,"SetTexture","System.Void",{"System.Int32","UnityEngine.Texture"},{&e.propertyId,e.texture.Get(r)});
            for(int property:{e.fadeAlphaId,e.fadeClipId}){float opaque=1;Invoke(r,block,"SetFloat","System.Void",{"System.Int32","System.Single"},{&property,&opaque});}
            Invoke(r,renderer,"SetPropertyBlock","System.Void",{"UnityEngine.MaterialPropertyBlock"},{block});
        }catch(const std::exception& ex){error=ex.what();}
    }
    void Clear(Runtime& r){CleanupBatch cleanup;for(auto it=entries_.begin();it!=entries_.end();){bool done=false;cleanup.Step([&]{Release(r,it->second);done=true;});if(done)it=entries_.erase(it);else ++it;}cleanup.Finish();error.clear();}
    void Update(Runtime& r,const std::map<int,std::pair<Object*,int>>& displays,bool enabled){
        if(displays.empty()){Clear(r);return;}
        error.clear();std::map<int,Object*> wanted;bool inactive=true;
        for(const auto& [slot,target]:displays)if(target.second==profile.unit&&Alive(r,target.first)){
            auto* go=Invoke(r,target.first,"get_gameObject","UnityEngine.GameObject");
            auto* list=Invoke(r,go,"GetComponentsInChildren","UnityEngine.Component[]",{"System.Type","System.Boolean"},{r.SystemType("UnityEngine.SkinnedMeshRenderer"),&inactive});
            for(auto* renderer:r.Items(list,128))if(r.View().ReadString(Invoke(r,renderer,"get_name","System.String")).value_or("")=="mesh_cloth")
                wanted[r.Value<int>(Invoke(r,renderer,"GetInstanceID","System.Int32"))]=renderer;
        }
        for(auto it=entries_.begin();it!=entries_.end();){
            auto found=wanted.find(it->first);
            if(found!=wanted.end()&&found->second==it->second.renderer.Get(r)&&Invoke(r,found->second,"get_sharedMaterial","UnityEngine.Material")==it->second.material.Get(r)){try{Paint(r,it->second,enabled);}catch(const std::exception& ex){error=ex.what();}++it;continue;}
            Release(r,it->second);it=entries_.erase(it);
        }
        for(auto [id,renderer]:wanted)if(!entries_.contains(id)){
            auto& e=entries_.try_emplace(id).first->second;e.renderer=Ref(r,renderer);
            try{
                auto* original=Invoke(r,renderer,"get_sharedMaterial","UnityEngine.Material");Require(Alive(r,original),"Native body material is not loaded");
                const auto name=r.View().ReadString(Invoke(r,original,"get_name","System.String")).value_or("");

                e.original=Ref(r,original);auto* material=r.New("UnityEngine.Material",false);
                e.material=Ref(r,material);r.Invoke(r.Method("UnityEngine.Material",".ctor","System.Void",{"UnityEngine.Material"}),material,{original});
                auto* block=r.New("UnityEngine.MaterialPropertyBlock");e.block=Ref(r,block);
                Invoke(r,renderer,"GetPropertyBlock","System.Void",{"UnityEngine.MaterialPropertyBlock"},{block});
                Object* source{};
                for(const auto* candidate:{"_DiffuseMap","_BaseMap","_MainTex"}){
                    auto* key=r.String(candidate);
                    if(!r.Value<bool>(Invoke(r,original,"HasProperty","System.Boolean",{"System.String"},{key})))continue;
                    source=Invoke(r,block,"GetTexture","UnityEngine.Texture",{"System.String"},{key});
                    if(!Alive(r,source))source=Invoke(r,original,"GetTexture","UnityEngine.Texture",{"System.String"},{key});
                    if(Alive(r,source)&&r.Value<int>(Invoke(r,source,"get_width","System.Int32"))>32){e.property=candidate;break;}
                    source=nullptr;
                }
                Require(source!=nullptr,"Body material has no supported albedo texture: "+name);
                auto propertyId=[&](const char* name){return r.Value<int>(r.Invoke(r.Method("UnityEngine.Shader","PropertyToID","System.Int32",{"System.String"},true),nullptr,{r.String(name)}));};
                e.propertyId=propertyId(e.property.c_str());e.fadeAlphaId=propertyId("_FadeAlpha");e.fadeClipId=propertyId("_FadeClip");
                auto* property=r.String(e.property);e.originalTexture=Ref(r,source);
                auto* texture=Texture(r,source,e);e.texture=Ref(r,texture);Paint(r,e,enabled);
                Invoke(r,material,"SetTexture","System.Void",{"System.String","UnityEngine.Texture"},{property,texture});
                Invoke(r,renderer,"set_sharedMaterial","System.Void",{"UnityEngine.Material"},{material});
                error.clear();
            }catch(const std::exception& ex){error=ex.what();try{Release(r,e);entries_.erase(id);}catch(...){error+="; skin cleanup pending";}throw;}
        }
    }
};
}
