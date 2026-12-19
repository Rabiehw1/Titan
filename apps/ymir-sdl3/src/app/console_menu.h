// In-game menu chrome. Original opening artwork, 2026-12-19.
#pragma once
#include <algorithm>
#include <cmath>

namespace console_menu {
constexpr ImU32 panel = IM_COL32(16,28,43,255), accent = IM_COL32(103,203,255,255);
constexpr ImU32 tint = IM_COL32(103,203,255,44), line = IM_COL32(210,225,255,48);
constexpr ImU32 heading = IM_COL32(164,210,255,255);
struct Skin {
    Skin() {
        ImGui::PushStyleColor(ImGuiCol_WindowBg,panel);
        ImGui::PushStyleColor(ImGuiCol_ChildBg,IM_COL32(12,16,28,172));
        ImGui::PushStyleColor(ImGuiCol_Text,IM_COL32(243,246,255,255));
        ImGui::PushStyleColor(ImGuiCol_TextDisabled,IM_COL32(175,185,207,255));
        ImGui::PushStyleColor(ImGuiCol_Border,line);
        ImGui::PushStyleColor(ImGuiCol_Separator,line);
        ImGui::PushStyleColor(ImGuiCol_Button,IM_COL32(180,205,255,15));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered,tint);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive,IM_COL32(103,203,255,92));
        ImGui::PushStyleColor(ImGuiCol_Header,tint);
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered,IM_COL32(103,203,255,66));
        ImGui::PushStyleColor(ImGuiCol_CheckMark,accent);
        ImGui::PushStyleColor(ImGuiCol_SliderGrab,accent);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,ImGui::GetFontSize());
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding,ImGui::GetFontSize()*.48f);
        ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign,ImVec2(.08f,.5f));
    }
    ~Skin(){ ImGui::PopStyleVar(3); ImGui::PopStyleColor(13); }
};
struct Layout {
    float w,h,gap,side,body;
    bool wide;
    Layout(){
        auto size=ImGui::GetIO().DisplaySize;
        float font=ImGui::GetFontSize();
        h=std::max(1.f,std::min(size.y*.94f,std::max(size.y*.825f,24.f*font)));
        gap=h*.043f;
        side=std::min(size.x*.95f,std::max(h*.553f,font*13.f));
        wide=size.x>=side+gap+font*33.f;
        body=std::max(1.f,std::min(wide?size.x*.96f-side-gap:size.x*.96f,std::max(h*1.22f,font*34.f)));
        w=body+side+gap;
    }
    void position(bool settings,bool parent=false) const {
        auto size=ImGui::GetIO().DisplaySize;
        float shift=wide&&settings?(parent?-(body+gap):(side+gap)):0.f;
        ImGui::SetNextWindowPos({(size.x+shift)*.5f,size.y*.5f},ImGuiCond_Always,{.5f,.5f});
        ImGui::SetNextWindowSize({settings&&!parent?body:side,h},ImGuiCond_Always);
    }
};
inline void shade(){
    ImGui::GetBackgroundDrawList()->AddRectFilled({0,0},ImGui::GetIO().DisplaySize,IM_COL32(7,14,26,207));
}
// Keep the full 1344 x 756 source on the GPU. Limit the crop to the
// decorative sides so the emblem, wordmark and subtitle stay together.
inline void art(ImTextureID texture, float height) {
    const float width = ImGui::GetContentRegionAvail().x;
    if (width <= 0 || height <= 0) return;
    const float h = std::min(height, width / 1.25f);
    const float w = std::min(width, h * (16.f / 9.f));
    const float u = .5f * (1.f - w / (h * (16.f / 9.f)));
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImVec2 a(std::round(p.x + (width-w)*.5f), std::round(p.y + (height-h)*.5f));
    const ImVec2 b(a.x + std::round(w), a.y + std::round(h));
    auto* dl = ImGui::GetWindowDrawList();
    if (texture != ImTextureID{}) {
        dl->AddImage(texture, a, b, {u,0}, {1.f-u,1});
        const ImU32 clear = panel & ~IM_COL32_A_MASK;
        const float edge = h * .075f;
        dl->AddRectFilledMultiColor(a, {a.x+edge,b.y}, panel,clear,clear,panel);
        dl->AddRectFilledMultiColor({b.x-edge,a.y}, b, clear,panel,panel,clear);
        dl->AddRectFilledMultiColor(a, {b.x,a.y+edge}, panel,panel,clear,clear);
        dl->AddRectFilledMultiColor({a.x,b.y-edge}, b, clear,clear,panel,panel);
    } else {
        constexpr auto title = "TITAN / Saturn";
        const ImVec2 size = ImGui::CalcTextSize(title);
        dl->AddText({p.x+(width-size.x)*.5f,p.y+(height-size.y)*.5f}, heading, title);
    }
    ImGui::Dummy({width,height});
}
inline bool button(const char* label,bool hot,float height){
    ImGui::PushStyleColor(ImGuiCol_Button,hot?tint:IM_COL32(0,0,0,0));
    bool hit=ImGui::Button(label,{-1,height});
    ImGui::PopStyleColor();
    if(hot){
        auto a=ImGui::GetItemRectMin(), b=ImGui::GetItemRectMax();
        auto* dl=ImGui::GetWindowDrawList();
        dl->AddRect(a,b,accent,ImGui::GetStyle().FrameRounding);
        float x=b.x-height*.35f,y=(a.y+b.y)*.5f,r=height*.09f;
        dl->AddLine({x-r,y-r},{x,y},accent,2);
        dl->AddLine({x,y},{x-r,y+r},accent,2);
    }
    return hit;
}
constexpr auto flags=ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoCollapse;
inline void parentCard(ImTextureID texture, const char* exitLabel){
    Layout l;
    if(!l.wide)return;
    l.position(true,true);
    if(ImGui::Begin("##GameActions",nullptr,flags|ImGuiWindowFlags_NoInputs|ImGuiWindowFlags_NoFocusOnAppearing)){
        float r=std::max(ImGui::GetFrameHeight(),l.h*.086f);
        art(texture, std::max(1.f,ImGui::GetContentRegionAvail().y-5*r-7*ImGui::GetStyle().ItemSpacing.y-2));
        button("Resume game",false,r);button("Save state",false,r);button("Load state",false,r);
        button("Settings",true,r);ImGui::Separator();button(exitLabel,false,r);
    }
    ImGui::End();
}
inline int tabs(int current){
    const char* names[]={"General","Video","Audio","Controllers","Saturn"};
    int next=current;
    float full=ImGui::GetContentRegionAvail().x,total=0;
    for(auto name:names)total+=ImGui::CalcTextSize(name).x;
    float spacing=ImGui::GetStyle().ItemSpacing.x;
    float pad=(full-total-4*spacing)/5.f;
    for(int i=0;i<5;++i){
        if(pad<0 && i!=current && i!=(current+1)%5)continue;
        if(i && (pad>=0 || (i==current?current==4:true)))ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text,current==i?accent:IM_COL32(224,230,243,255));
        ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign,ImVec2(.5f,.5f));
        if(ImGui::Button(names[i],{pad<0?(full-spacing)*.5f:ImGui::CalcTextSize(names[i]).x+pad,ImGui::GetFrameHeight()*1.23f}))next=i;
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        if(i==current){
            auto a=ImGui::GetItemRectMin(), b=ImGui::GetItemRectMax();
            ImGui::GetWindowDrawList()->AddLine({a.x,b.y},b,accent,2);
        }
    }
    return next;
}
} // namespace console_menu
