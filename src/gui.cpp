#include "gui.hpp"
#include "application.hpp"
#include <d3d11.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <commdlg.h>
#include <shellapi.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_impl_win32.h>
#include <imgui_impl_dx11.h>
#include <array>
#include <chrono>
#include <cmath>
#include <map>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace kettle {
namespace {
using Microsoft::WRL::ComPtr;
constexpr UINT WakeMessage = WM_APP + 1, TrayMessage = WM_APP + 2;
constexpr ImVec4 Ink{.145f,.145f,.145f,1}, Muted{.45f,.45f,.45f,1}, White{1,1,1,1};
// This face has an 18-unit ascent/descent span. At 18 px its pixel strokes
// land on whole pixels instead of squeezing the c/e apertures shut.
constexpr float BodySize = 18, TitleSize = 27, SidebarWidth = 244, RowHeight = 36;
struct TextInk {
    ImVec2 min{FLT_MAX,FLT_MAX}, max{-FLT_MAX,-FLT_MAX};
    float advance = 0;
    bool visible = false;
};
TextInk text_ink(ImFont* font, float size, std::string_view text) {
    auto* baked = font->GetFontBaked(size);
    const float factor = size / baked->Size;
    TextInk ink;
    const char* cursor = text.data(); const char* end = cursor + text.size();
    while (cursor < end) {
        unsigned int codepoint = 0;
        const int count = ImTextCharFromUtf8(&codepoint,cursor,end);
        if (!count) break;
        cursor += count;
        const auto* glyph = baked->FindGlyph(static_cast<ImWchar>(codepoint));
        if (!glyph) continue;
        if (glyph->Visible) {
            ink.visible = true;
            ink.min.x = std::min(ink.min.x,ink.advance + glyph->X0 * factor);
            ink.min.y = std::min(ink.min.y,glyph->Y0 * factor);
            ink.max.x = std::max(ink.max.x,ink.advance + glyph->X1 * factor);
            ink.max.y = std::max(ink.max.y,glyph->Y1 * factor);
        }
        ink.advance += glyph->AdvanceX * factor;
    }
    return ink;
}
void check(HRESULT code, const char* message) { if (FAILED(code)) throw Error(message); }
std::optional<Path> file_dialog(HWND owner, bool saving) {
    std::array<wchar_t, 32768> name{};
    if (saving) wcscpy_s(name.data(), name.size(), L"accounts-metadata.json");
    OPENFILENAMEW dialog{}; dialog.lStructSize = sizeof(dialog); dialog.hwndOwner = owner;
    dialog.lpstrFilter = L"JSON files\0*.json\0All files\0*.*\0"; dialog.lpstrFile = name.data();
    dialog.nMaxFile = static_cast<DWORD>(name.size()); dialog.lpstrDefExt = L"json";
    dialog.Flags = OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST | (saving ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    if (saving ? GetSaveFileNameW(&dialog) : GetOpenFileNameW(&dialog)) return Path(name.data());
    if (CommDlgExtendedError()) throw Error("Cannot open file chooser.");
    return std::nullopt;
}
struct Texture {
    ComPtr<ID3D11ShaderResourceView> view;
    ImTextureRef ref() const { return ImTextureRef(reinterpret_cast<ImTextureID>(view.Get())); }
};
class Window {
    HINSTANCE instance_ = GetModuleHandleW(nullptr);
    HWND hwnd_ = nullptr;
    bool registered_ = false, imgui_ = false, platform_ = false, renderer_ = false, com_ = false;
    bool choosing_ = false, checking_ = false, done_ = false, tray_ = false;
    int choice_ = 0;
    UINT resize_width_ = 0, resize_height_ = 0;
    float scale_ = 1;
    Application* app_ = nullptr;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGISwapChain> swap_;
    ComPtr<ID3D11RenderTargetView> target_;
    ComPtr<ID3D11SamplerState> pixel_sampler_;
    ComPtr<IWICImagingFactory> imaging_;
    std::map<int, Texture> icons_;
    Texture avatar_;
    std::string avatar_path_, selected_, filter_key_, toast_;
    std::filesystem::file_time_type avatar_time_{};
    std::chrono::steady_clock::time_point toast_until_{};
    std::array<char, 256> search_{}, key_{};
    std::array<char, 32768> launch_{};
    bool launch_enabled_ = false;
    std::map<Category, bool> expanded_;
    Projection projection_;
    uint64_t projected_revision_ = UINT64_MAX;
    ImFont* font_ = nullptr;
    ImGuiStyle base_style_{};
    float style_scale_ = 0;
    Path preview_;
    std::vector<std::string> errors_;
    size_t extra_errors_ = 0;
    ImGuiID error_owner_ = 0;
    int error_dismissed_frame_ = -1;
    float checked_options_width_ = 0;

    void save_preview(const Path& path) {
        ComPtr<ID3D11Texture2D> buffer, staging;
        check(swap_->GetBuffer(0,IID_PPV_ARGS(&buffer)),"Cannot read rendered preview.");
        D3D11_TEXTURE2D_DESC description{}; buffer->GetDesc(&description);
        description.Usage = D3D11_USAGE_STAGING; description.BindFlags = description.MiscFlags = 0; description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        check(device_->CreateTexture2D(&description,nullptr,&staging),"Cannot create preview readback.");
        std::vector<BYTE> pixels(static_cast<size_t>(description.Width) * description.Height * 4);
        context_->CopyResource(staging.Get(),buffer.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        check(context_->Map(staging.Get(),0,D3D11_MAP_READ,0,&mapped),"Cannot map rendered preview.");
        for (UINT y = 0; y < description.Height; ++y) {
            const auto* source = static_cast<const BYTE*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
            auto* target = pixels.data() + static_cast<size_t>(y) * description.Width * 4;
            for (UINT x = 0; x < description.Width; ++x) {
                target[x*4] = source[x*4+2]; target[x*4+1] = source[x*4+1]; target[x*4+2] = source[x*4]; target[x*4+3] = source[x*4+3];
            }
        }
        context_->Unmap(staging.Get(),0);
        ComPtr<IWICStream> stream; ComPtr<IWICBitmapEncoder> encoder; ComPtr<IWICBitmapFrameEncode> frame;
        check(imaging_->CreateStream(&stream),"Cannot create preview stream.");
        check(stream->InitializeFromFilename(path.c_str(),GENERIC_WRITE),"Cannot write preview image.");
        check(imaging_->CreateEncoder(GUID_ContainerFormatPng,nullptr,&encoder),"Cannot create preview encoder.");
        check(encoder->Initialize(stream.Get(),WICBitmapEncoderNoCache),"Cannot initialize preview encoder.");
        check(encoder->CreateNewFrame(&frame,nullptr),"Cannot create preview frame.");
        check(frame->Initialize(nullptr),"Cannot initialize preview frame.");
        check(frame->SetSize(description.Width,description.Height),"Cannot size preview frame.");
        auto format = GUID_WICPixelFormat32bppBGRA;
        check(frame->SetPixelFormat(&format),"Cannot set preview pixel format.");
        if (format != GUID_WICPixelFormat32bppBGRA) throw Error("Unsupported preview pixel format.");
        check(frame->WritePixels(description.Height,description.Width * 4,static_cast<UINT>(pixels.size()),pixels.data()),"Cannot encode preview pixels.");
        check(frame->Commit(),"Cannot finish preview frame."); check(encoder->Commit(),"Cannot finish preview image.");
    }

    void label(std::string_view text, ImVec2 min, ImVec2 max, ImU32 color, float size = 0) {
        if (!size) size = BodySize * scale_;
        std::string owned;
        if (text.find_first_of("\n\r\t") != std::string_view::npos) {
            owned = text;
            for (char& c : owned) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
            text = owned;
        }
        auto ink = text_ink(font_,size,text);
        if (!ink.visible || max.x <= min.x || max.y <= min.y) return;
        if (ink.max.x - ink.min.x > max.x - min.x) {
            const auto dots = text_ink(font_,size,"...");
            auto* baked = font_->GetFontBaked(size);
            float advance = 0; size_t prefix = 0;
            const char* cursor = text.data(); const char* end = cursor + text.size();
            while (cursor < end) {
                unsigned int codepoint = 0;
                const int count = ImTextCharFromUtf8(&codepoint,cursor,end);
                if (!count) break;
                const auto* glyph = baked->FindGlyph(static_cast<ImWchar>(codepoint));
                const float next = advance + (glyph ? glyph->AdvanceX * size / baked->Size : 0);
                if (next + dots.max.x - ink.min.x > max.x - min.x) break;
                advance = next; cursor += count; prefix = static_cast<size_t>(cursor - text.data());
            }
            if (owned.empty()) owned.assign(text.data(),prefix);
            else owned.resize(prefix);
            owned += "..."; text = owned; ink = text_ink(font_,size,text);
        }
        const ImVec2 position{std::round(min.x - ink.min.x),std::round((min.y + max.y - ink.max.y - ink.min.y) * .5f)};
        if (checking_ && (position.y + ink.min.y < min.y - 1 || position.y + ink.max.y > max.y + 1)) throw Error("Text ink exceeds its row bounds.");
        const ImVec4 clip{min.x,min.y,max.x,max.y};
        ImGui::GetWindowDrawList()->AddText(font_,size,position,color,text.data(),text.data() + text.size(),0,&clip);
    }

    static LRESULT CALLBACK procedure(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* self = reinterpret_cast<Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<Window*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self)); self->hwnd_ = hwnd;
        }
        if (self && ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(hwnd, message, wparam, lparam)) return 1;
        if (self) switch (message) {
        case WM_SIZE:
            if (wparam != SIZE_MINIMIZED) { self->resize_width_ = LOWORD(lparam); self->resize_height_ = HIWORD(lparam); } return 0;
        case WM_DPICHANGED: {
            self->scale_ = static_cast<float>(HIWORD(wparam)) / 96;
            const auto* bounds = reinterpret_cast<RECT*>(lparam);
            SetWindowPos(hwnd, nullptr, bounds->left, bounds->top, bounds->right - bounds->left, bounds->bottom - bounds->top, SWP_NOZORDER | SWP_NOACTIVATE); return 0;
        }
        case WM_GETMINMAXINFO: {
            auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
            info->ptMinTrackSize = {static_cast<LONG>((self->choosing_ ? 360 : 660) * self->scale_), static_cast<LONG>((self->choosing_ ? 170 : 400) * self->scale_)}; return 0;
        }
        case WM_NCHITTEST: {
            POINT point{static_cast<short>(LOWORD(lparam)), static_cast<short>(HIWORD(lparam))}; ScreenToClient(hwnd, &point);
            RECT bounds{}; GetClientRect(hwnd, &bounds);
            if (point.y >= 0 && point.y < 32 * self->scale_ && point.x < bounds.right - 104 * self->scale_) return HTCAPTION;
            break;
        }
        case WM_CLOSE: self->close(); return 0;
        case WM_DESTROY: self->done_ = true; return 0;
        case TrayMessage:
            if (lparam == WM_LBUTTONDBLCLK) { ShowWindow(hwnd, SW_RESTORE); SetForegroundWindow(hwnd); }
            else if (lparam == WM_RBUTTONUP) {
                POINT point{}; GetCursorPos(&point);
                HMENU menu = CreatePopupMenu(); AppendMenuW(menu, MF_STRING, 1, L"Show"); AppendMenuW(menu, MF_STRING, 2, L"Exit");
                SetForegroundWindow(hwnd);
                const UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, point.x, point.y, 0, hwnd, nullptr);
                DestroyMenu(menu);
                if (command == 1) { ShowWindow(hwnd, SW_RESTORE); SetForegroundWindow(hwnd); }
                else if (command == 2) self->close();
            } return 0;
        case WM_ERASEBKGND: return 1;
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }
    void close() {
        try { if (app_) app_->flush(); done_ = true; }
        catch (const std::exception& error) {
            report_error(error.what());
            if (!checking_) { ShowWindow(hwnd_,SW_RESTORE); SetForegroundWindow(hwnd_); }
        }
    }
    void minimize() {
        NOTIFYICONDATAW data{}; data.cbSize = sizeof(data); data.hWnd = hwnd_; data.uID = 1;
        data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP; data.uCallbackMessage = TrayMessage;
        data.hIcon = LoadIconW(instance_, MAKEINTRESOURCEW(2)); wcscpy_s(data.szTip, L"Kettle");
        if (tray_ || Shell_NotifyIconW(NIM_ADD, &data)) { tray_ = true; ShowWindow(hwnd_, SW_HIDE); }
        else ShowWindow(hwnd_, SW_MINIMIZE);
    }
    void render_target() {
        ComPtr<ID3D11Texture2D> buffer;
        check(swap_->GetBuffer(0, IID_PPV_ARGS(&buffer)), "Cannot get display buffer.");
        check(device_->CreateRenderTargetView(buffer.Get(), nullptr, &target_), "Cannot create display target.");
    }
    Texture texture(IWICBitmapSource* image) {
        UINT width = 0, height = 0; check(image->GetSize(&width, &height), "Cannot read image size.");
        if (!width || !height || width > 4096 || height > 4096) throw Error("Unsupported image dimensions.");
        ComPtr<IWICFormatConverter> converted;
        check(imaging_->CreateFormatConverter(&converted), "Cannot convert image.");
        check(converted->Initialize(image, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom), "Cannot decode image pixels.");
        std::vector<unsigned char> pixels(static_cast<size_t>(width) * height * 4);
        check(converted->CopyPixels(nullptr, width * 4, static_cast<UINT>(pixels.size()), pixels.data()), "Cannot read image pixels.");
        D3D11_TEXTURE2D_DESC description{}; description.Width = width; description.Height = height;
        description.MipLevels = description.ArraySize = 1; description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        description.SampleDesc.Count = 1; description.Usage = D3D11_USAGE_IMMUTABLE; description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA data{pixels.data(), width * 4, 0}; ComPtr<ID3D11Texture2D> resource;
        check(device_->CreateTexture2D(&description, &data, &resource), "Cannot upload image.");
        Texture result; check(device_->CreateShaderResourceView(resource.Get(), nullptr, &result.view), "Cannot create image view.");
        return result;
    }
    Texture resource_texture(int id) {
        const auto resource = FindResourceW(instance_, MAKEINTRESOURCEW(id), RT_RCDATA);
        const auto size = SizeofResource(instance_, resource);
        const auto bytes = static_cast<BYTE*>(LockResource(LoadResource(instance_, resource)));
        if (!resource || !size || !bytes) throw Error("Required icon resource is missing.");
        ComPtr<IWICStream> stream; check(imaging_->CreateStream(&stream), "Cannot read icon.");
        check(stream->InitializeFromMemory(bytes, size), "Cannot read icon bytes.");
        ComPtr<IWICBitmapDecoder> decoder;
        check(imaging_->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder), "Cannot decode icon.");
        ComPtr<IWICBitmapFrameDecode> frame; check(decoder->GetFrame(0, &frame), "Cannot read icon frame.");
        return texture(frame.Get());
    }
    void toast(std::string value) { toast_ = std::move(value); toast_until_ = std::chrono::steady_clock::now() + std::chrono::seconds(4); }
    void report_error(std::string message) {
        if (message.empty() || std::find(errors_.begin(),errors_.end(),message) != errors_.end()) return;
        if (errors_.size() < 64) errors_.push_back(std::move(message)); else ++extra_errors_;
        toast_.clear();
    }
    template<class Action> void action(Action&& work) { try { work(); } catch (const std::exception& error) { report_error(error.what()); } }
    void check_popup_bounds() const {
        if (!checking_) return;
        const auto min = ImGui::GetWindowPos(), size = ImGui::GetWindowSize();
        const auto* viewport = ImGui::GetMainViewport();
        if (min.x < viewport->Pos.x - 1 || min.y < viewport->Pos.y - 1 ||
            min.x + size.x > viewport->Pos.x + viewport->Size.x + 1 || min.y + size.y > viewport->Pos.y + viewport->Size.y + 1)
            throw Error("Popup exceeds the application window bounds: " + std::string(ImGui::GetCurrentWindow()->Name) +
                        " frame " + std::to_string(ImGui::GetFrameCount()) + " pos " + std::to_string(min.x) + "," + std::to_string(min.y) +
                        " size " + std::to_string(size.x) + "," + std::to_string(size.y) + " viewport " + std::to_string(viewport->Size.x) + "," + std::to_string(viewport->Size.y));
    }
    void error_popup() {
        if (errors_.empty() || error_dismissed_frame_ == ImGui::GetFrameCount()) return;
        const auto id = ImGui::GetID("Operation error");
        if (error_owner_ && error_owner_ != id) return;
        if (!error_owner_) {
            // Nest inside an active modal, preserving the form and its unsaved input.
            const auto* modal = ImGui::GetTopMostPopupModal();
            if (modal && modal != ImGui::GetCurrentWindow()) return;
            error_owner_ = id; ImGui::OpenPopup("Operation error");
        }
        std::string message;
        for (const auto& error : errors_) { if (!message.empty()) message += "\n\n"; message += error; }
        if (extra_errors_) message += "\n\n" + std::to_string(extra_errors_) + " additional operations failed.";
        const auto* viewport = ImGui::GetMainViewport();
        const float width = std::min(420 * scale_,viewport->Size.x - 32 * scale_);
        const float text_height = ImGui::CalcTextSize(message.c_str(),nullptr,false,width - 36 * scale_).y;
        const float height = std::min(std::max(180 * scale_,text_height + 120 * scale_),viewport->Size.y - 32 * scale_);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{16 * scale_,14 * scale_});
        ImGui::SetNextWindowPos({viewport->Pos.x + (viewport->Size.x - width) * .5f,viewport->Pos.y + (viewport->Size.y - height) * .5f},ImGuiCond_Always);
        ImGui::SetNextWindowSize({width,height},ImGuiCond_Always);
        if (ImGui::BeginPopupModal("Operation error",nullptr,ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar)) {
            check_popup_bounds();
            ImGui::TextUnformatted("Error"); ImGui::SameLine(); ImGui::SetCursorPosX(width - 48 * scale_);
            bool dismiss = icon("Close error",101);
            ImGui::Spacing();
            ImGui::BeginChild("message",{0,std::max(1.f,height - ImGui::GetCursorPosY() - 62 * scale_)},ImGuiChildFlags_None,ImGuiWindowFlags_NoSavedSettings);
            ImGui::PushTextWrapPos(0); ImGui::TextUnformatted(message.c_str()); ImGui::PopTextWrapPos();
            ImGui::EndChild();
            ImGui::SetCursorPos({width - 112 * scale_,height - 48 * scale_});
            dismiss |= ImGui::Button("OK",{96 * scale_,34 * scale_});
            dismiss |= ImGui::IsKeyPressed(ImGuiKey_Escape);
            if (checking_ && (ImGui::GetFrameCount() == 14 || ImGui::GetFrameCount() == 26)) dismiss = true;
            if (dismiss) {
                ImGui::CloseCurrentPopup(); errors_.clear(); extra_errors_ = 0; error_owner_ = 0; error_dismissed_frame_ = ImGui::GetFrameCount();
            }
            ImGui::EndPopup();
        }
        ImGui::PopStyleVar();
    }
    void pixel_sampling() {
        ImGui::GetWindowDrawList()->AddCallback([](const ImDrawList*,const ImDrawCmd* command) {
            auto* self = static_cast<Window*>(command->UserCallbackData);
            auto* sampler = self->pixel_sampler_.Get(); self->context_->PSSetSamplers(0,1,&sampler);
        },this);
    }
    void pixel_image(int id, ImVec2 size) {
        pixel_sampling(); ImGui::Image(icons_.at(id).ref(),size);
        // Only the sampler changed. A full reset also maps the projection
        // constant buffer and rebinds every unrelated pipeline state per icon.
        ImGui::GetWindowDrawList()->AddCallback(ImGui::GetPlatformIO().DrawCallback_SetSamplerLinear,nullptr);
    }
    bool icon(const char* label, int id, float size = 24) {
        ImGui::PushStyleColor(ImGuiCol_Button, {0,0,0,0});
        pixel_sampling();
        const bool clicked = ImGui::ImageButton(label, icons_.at(id).ref(), {size * scale_, size * scale_}, {0,0}, {1,1});
        ImGui::GetWindowDrawList()->AddCallback(ImGui::GetPlatformIO().DrawCallback_SetSamplerLinear,nullptr);
        ImGui::PopStyleColor(); return clicked;
    }
    void header() {
        const auto width = ImGui::GetWindowWidth();
        auto* draw = ImGui::GetWindowDrawList(); const auto pos = ImGui::GetWindowPos();
        draw->AddRectFilled(pos, {pos.x + width, pos.y + 32 * scale_}, IM_COL32(247,247,247,255));
        draw->AddLine({pos.x,pos.y + 32 * scale_}, {pos.x + width,pos.y + 32 * scale_}, IM_COL32(229,229,229,255));
        label("kettle",{pos.x + 12 * scale_,pos.y},{pos.x + width - 100 * scale_,pos.y + 32 * scale_},ImGui::GetColorU32(Ink));
        ImGui::SetCursorPos({width - 100 * scale_, 0});
        if (!choosing_) { if (icon("More actions", 104)) ImGui::OpenPopup("more"); ImGui::SameLine(0, 1 * scale_); }
        else ImGui::Dummy({32 * scale_, 32 * scale_});
        ImGui::SameLine(0, 1 * scale_); if (icon("Minimize", 103)) minimize();
        ImGui::SameLine(0, 1 * scale_); if (icon("Close", 101)) close();
    }
    void chooser() {
        const auto width = ImGui::GetWindowWidth();
        const auto title = text_ink(font_,ImGui::GetFontSize(),"Choose an interface");
        ImGui::SetCursorPos({std::round((width - title.max.x - title.min.x) * .5f),54 * scale_}); ImGui::TextUnformatted("Choose an interface");
        const float button_width = (width - 60 * scale_) / 2;
        ImGui::SetCursorPos({24 * scale_, 90 * scale_});
        if (ImGui::Button("CLI", {button_width, 40 * scale_})) { choice_ = 1; done_ = true; }
        ImGui::SameLine(0, 12 * scale_);
        if (ImGui::Button("GUI", {button_width, 40 * scale_})) { choice_ = 2; done_ = true; }
    }
    void update_projection() {
        if (projected_revision_ != app_->revision() || filter_key_ != search_.data()) {
            projection_ = project(app_->accounts(), search_.data(), expanded_);
            projected_revision_ = app_->revision(); filter_key_ = search_.data();
        }
        if (!selected_.empty() && !app_->accounts().contains(selected_)) selected_.clear();
        if (selected_.empty()) for (const auto& row : projection_.rows) if (!row.group) { selected_ = row.id; break; }
    }
    void sidebar(float height) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, {247.f/255,247.f/255,247.f/255,1});
        ImGui::SetCursorPos({0,32 * scale_});
        ImGui::BeginChild("sidebar", {SidebarWidth * scale_, height}, ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);
        ImGui::SetCursorPos({8 * scale_,12 * scale_}); pixel_image(107,{24 * scale_,24 * scale_});
        ImGui::SetCursorPos({34 * scale_,11 * scale_}); ImGui::SetNextItemWidth((SidebarWidth - 70) * scale_);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, {0,0,0,0});
        ImGui::InputTextWithHint("##search", "Search", search_.data(), search_.size()); ImGui::PopStyleColor();
        ImGui::SetCursorPos({(SidebarWidth - 34) * scale_,8 * scale_});
        if (icon("Add account from clipboard", 102)) action([&] { selected_ = app_->add(clipboard_text()); toast("Account added."); });
        ImGui::SetCursorPos({8 * scale_,50 * scale_});
        ImGui::BeginChild("accounts", {(SidebarWidth - 16) * scale_, std::max(1.f, height - 80 * scale_)});
        ImGuiListClipper clipper; clipper.Begin(static_cast<int>(projection_.rows.size()), RowHeight * scale_);
        while (clipper.Step()) for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const auto& row = projection_.rows[static_cast<size_t>(i)]; ImGui::PushID(row.group ? "group" : "account"); ImGui::PushID(row.id.c_str());
            if (ImGui::Selectable("##row", !row.group && selected_ == row.id, ImGuiSelectableFlags_AllowDoubleClick | static_cast<ImGuiSelectableFlags>(ImGuiSelectableFlags_NoPadWithHalfSpacing), {0,(RowHeight - 4) * scale_})) {
                if (row.group) { expanded_[row.category] = !(expanded_.contains(row.category) ? expanded_[row.category] : true); projected_revision_ = UINT64_MAX; }
                else { selected_ = row.id; if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) action([&] { if (!app_->switch_account(selected_)) throw Error("Worker queue is full."); toast("Preparing account…"); }); }
            }
            const auto row_min = ImGui::GetItemRectMin(), row_max = ImGui::GetItemRectMax();
            std::string display;
            if (row.group) display = row.label;
            if (row.group && row.category != Category::Unknown) for (char& c : display) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
            label(row.group ? std::string_view(display) : std::string_view(row.label),{row_min.x + 8 * scale_,row_min.y},{row_max.x - 8 * scale_,row_max.y},ImGui::GetColorU32(row.group ? Muted : Ink));
            if (!row.group && ImGui::BeginPopupContextItem("account-menu")) {
                selected_ = row.id;
                if (ImGui::MenuItem("Refresh")) action([&] { app_->refresh(selected_); });
                if (ImGui::MenuItem("Copy name")) action([&] { set_clipboard(row.label); });
                if (ImGui::MenuItem("Copy Steam ID")) action([&] { set_clipboard(text(app_->accounts()[selected_], "steamid")); });
                if (ImGui::MenuItem("Open profile")) action([&] { open_url("https://steamcommunity.com/profiles/" + text(app_->accounts()[selected_], "steamid")); });
                ImGui::EndPopup();
            }
            ImGui::PopID(); ImGui::PopID();
        }
        if (projection_.rows.empty()) ImGui::TextColored(Muted, "%s", app_->accounts().empty() ? "No accounts." : "No matches.");
        ImGui::EndChild();
        ImGui::SetCursorPos({15 * scale_,height - 22 * scale_});
        ImGui::TextColored(Muted, "%zu account%s", projection_.matches, projection_.matches == 1 ? "" : "s");
        ImGui::EndChild(); ImGui::PopStyleColor();
    }
    void avatar(const Json* record) {
        const auto path = record ? text(*record, "avatar_path") : "";
        std::filesystem::file_time_type time{};
        std::error_code error;
        if (!path.empty()) time = std::filesystem::last_write_time(Path(wide(path)), error);
        if (path != avatar_path_ || time != avatar_time_) {
            avatar_path_ = path; avatar_time_ = time; avatar_.view.Reset();
            if (!path.empty() && !error) {
                try {
                    ComPtr<IWICBitmapDecoder> decoder;
                    check(imaging_->CreateDecoderFromFilename(wide(path).c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder), "Cannot decode avatar.");
                    ComPtr<IWICBitmapFrameDecode> frame; check(decoder->GetFrame(0, &frame), "Cannot decode avatar frame.");
                    avatar_ = texture(frame.Get());
                } catch (const std::exception&) { avatar_.view.Reset(); }
            }
        }
        if (avatar_.view) ImGui::Image(avatar_.ref(), {42 * scale_,42 * scale_});
        else {
            const auto position = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddRectFilled(position, {position.x + 42 * scale_,position.y + 42 * scale_}, IM_COL32(239,239,239,255), 4 * scale_);
            ImGui::Dummy({42 * scale_,42 * scale_});
        }
    }
    void detail(float height) {
        ImGui::SetCursorPos({(SidebarWidth + 1) * scale_,32 * scale_});
        ImGui::BeginChild("detail", {0,height}); const auto width = ImGui::GetWindowWidth();
        const Json* record = selected_.empty() ? nullptr : &app_->accounts()[selected_];
        const auto name = record ? text(*record, "persona_name", selected_) : "Select an account";
        ImGui::SetCursorPos({24 * scale_,25 * scale_}); avatar(record);
        const auto origin = ImGui::GetWindowPos();
        label(name,{origin.x + 78 * scale_,origin.y + 25 * scale_},{origin.x + width - 54 * scale_,origin.y + 67 * scale_},ImGui::GetColorU32(Ink),(record ? TitleSize : BodySize) * scale_);
        ImGui::SetCursorPos({width - 52 * scale_,32 * scale_});
        ImGui::BeginDisabled(!record); if (icon("Open Steam profile",105)) action([&] { open_url("https://steamcommunity.com/profiles/" + text(*record,"steamid")); }); ImGui::EndDisabled();
        ImGui::SetCursorPos({24 * scale_,94 * scale_});
        ImGui::GetWindowDrawList()->AddLine({origin.x + 24 * scale_,origin.y + 94 * scale_},{origin.x + width - 24 * scale_,origin.y + 94 * scale_},IM_COL32(229,229,229,255));
        const auto sid = record ? text(*record,"steamid","—") : "—";
        ImGui::SetCursorPos({24 * scale_,113 * scale_}); ImGui::TextColored(Muted,"Steam ID");
        ImGui::SetCursorPos({width - 50 * scale_ - ImGui::CalcTextSize(sid.c_str()).x,113 * scale_}); ImGui::TextUnformatted(sid.c_str());
        ImGui::SetCursorPos({width - 46 * scale_,108 * scale_});
        ImGui::BeginDisabled(!record); if (icon("Copy Steam ID",106)) action([&] { set_clipboard(sid); toast("Steam ID copied."); }); ImGui::EndDisabled();
        ImGui::SetCursorPos({24 * scale_,height - 53 * scale_});
        ImGui::BeginDisabled(!record);
        ImGui::PushStyleColor(ImGuiCol_Button, {0,0,0,0}); ImGui::PushStyleColor(ImGuiCol_Text, Muted);
        if (ImGui::Button("Options", {100 * scale_,36 * scale_})) {
            const auto options = record->value("options",Json::object()); launch_enabled_ = options.value("launch_override",false);
            const auto line = text(*record,"launch_options"); strncpy_s(launch_.data(),launch_.size(),line.c_str(),_TRUNCATE); ImGui::OpenPopup("Account options");
        }
        ImGui::PopStyleColor(2);
        ImGui::SetCursorPos({140 * scale_,height - 53 * scale_});
        ImGui::PushStyleColor(ImGuiCol_Button, {.16f,.16f,.16f,1}); ImGui::PushStyleColor(ImGuiCol_ButtonHovered,{.24f,.24f,.24f,1}); ImGui::PushStyleColor(ImGuiCol_Text, White);
        if (ImGui::Button("Switch account", {std::max(1.f,width - 164 * scale_),36 * scale_})) action([&] { if (!app_->switch_account(selected_)) throw Error("Worker queue is full."); toast("Preparing account…"); });
        ImGui::PopStyleColor(3); ImGui::EndDisabled();
        if (checking_ && (ImGui::GetFrameCount() == 3 || ImGui::GetFrameCount() == 32)) {
            launch_enabled_ = true; strcpy_s(launch_.data(),launch_.size(),"-synthetic-unsaved"); ImGui::OpenPopup("Account options");
        }
        if (checking_ && ImGui::GetFrameCount() == 15 && !ImGui::IsPopupOpen("Account options")) throw Error("Error dialog discarded the underlying options popup.");
        if (checking_ && ImGui::GetFrameCount() == 15 && std::string_view(launch_.data()) != "-synthetic-unsaved") throw Error("Error dialog discarded unsaved options.");
        options_popup();
        ImGui::EndChild();
    }
    void options_popup() {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{16 * scale_,14 * scale_});
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,1);
        const auto* viewport = ImGui::GetMainViewport();
        const float width = std::min(340 * scale_,viewport->Size.x - 32 * scale_);
        ImGui::SetNextWindowPos(viewport->GetCenter(),ImGuiCond_Always,{.5f,.5f});
        ImGui::SetNextWindowSize({width,0},ImGuiCond_Always);
        ImGui::SetNextWindowSizeConstraints({width,0},{width,viewport->Size.y - 32 * scale_});
        if (ImGui::BeginPopupModal("Account options",nullptr,ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings)) {
            check_popup_bounds();
            if (checking_) {
                if (checked_options_width_ && std::abs(checked_options_width_ - ImGui::GetWindowWidth()) > 1) throw Error("Options popup width changed between frames.");
                checked_options_width_ = ImGui::GetWindowWidth();
                if (ImGui::GetFrameCount() == 48) launch_enabled_ = false;
                if (ImGui::GetFrameCount() == 64) launch_enabled_ = true;
            }
            ImGui::TextUnformatted("Account options"); ImGui::SameLine(); ImGui::SetCursorPosX(ImGui::GetWindowWidth() - 48 * scale_);
            if (icon("Close options",101)) ImGui::CloseCurrentPopup();
            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_CheckMark,{0,0,0,0});
            ImGui::Checkbox("Override launch options",&launch_enabled_);
            ImGui::PopStyleColor();
            if (launch_enabled_) {
                const auto min = ImGui::GetItemRectMin(); const float box = ImGui::GetFrameHeight();
                pixel_sampling(); ImGui::GetWindowDrawList()->AddImage(icons_.at(111).ref(),min,{min.x + box,min.y + box});
                ImGui::GetWindowDrawList()->AddCallback(ImGui::GetPlatformIO().DrawCallback_SetSamplerLinear,nullptr);
            }
            if (launch_enabled_) { ImGui::SetNextItemWidth(-1); ImGui::InputText("##launch",launch_.data(),launch_.size()); }
            ImGui::Spacing();
            const float button_width = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * .5f;
            if (ImGui::Button("Cancel",{button_width,34 * scale_}) || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
            ImGui::SameLine();
            if (ImGui::Button("Done",{button_width,34 * scale_})) action([&] { app_->set_launch(selected_,launch_enabled_,launch_.data()); ImGui::CloseCurrentPopup(); });
            if (checking_ && ImGui::GetFrameCount() == 8) action([] { parse_added_account("invalid synthetic clipboard"); });
            if (checking_ && ImGui::GetFrameCount() == 16) ImGui::CloseCurrentPopup();
            error_popup();
            ImGui::EndPopup();
        }
        ImGui::PopStyleVar(2);
    }
    void more() {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{12 * scale_,10 * scale_});
        bool open_key = false, open_remove = false;
        if (ImGui::BeginPopup("more")) {
            if (ImGui::MenuItem("Add from clipboard")) action([&] { selected_ = app_->add(clipboard_text()); toast("Account added."); });
            if (ImGui::MenuItem("Refresh account",nullptr,false,!selected_.empty())) action([&] { app_->refresh(selected_); });
            if (ImGui::MenuItem("Refresh all")) action([&] { app_->refresh_all(); toast("Refreshing accounts…"); });
            ImGui::Separator();
            if (ImGui::MenuItem("Import accounts…")) action([&] { if (const auto path=file_dialog(hwnd_,false)) toast("Imported " + std::to_string(app_->import_file(*path)) + " account(s)."); });
            if (ImGui::MenuItem("Export metadata…")) action([&] { if (const auto path=file_dialog(hwnd_,true)) { app_->export_file(*path); toast("Exported metadata; login credentials excluded."); } });
            if (ImGui::MenuItem("Steam API key…")) { strncpy_s(key_.data(),key_.size(),text(app_->settings(),"steam_api_key").c_str(),_TRUNCATE); open_key = true; }
            bool auto_launch = app_->settings().value("auto_launch_steam",true);
            if (ImGui::MenuItem("Auto-launch Steam",nullptr,&auto_launch)) action([&] { app_->set_auto_launch(auto_launch); });
            ImGui::Separator();
            if (ImGui::MenuItem("Remove account…",nullptr,false,!selected_.empty())) open_remove = true;
            ImGui::EndPopup();
        }
        if (open_key) ImGui::OpenPopup("Steam API key");
        if (open_remove) ImGui::OpenPopup("Remove account?");
        ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(),ImGuiCond_Appearing,{.5f,.5f});
        if (ImGui::BeginPopupModal("Steam API key",nullptr,ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
            ImGui::SetNextItemWidth(270 * scale_); ImGui::InputText("##key",key_.data(),key_.size(),ImGuiInputTextFlags_Password);
            if (ImGui::Button("Cancel")) { SecureZeroMemory(key_.data(),key_.size()); ImGui::CloseCurrentPopup(); }
            ImGui::SameLine(); if (ImGui::Button("Save")) action([&] { app_->set_api_key(key_.data()); SecureZeroMemory(key_.data(),key_.size()); ImGui::CloseCurrentPopup(); });
            error_popup();
            ImGui::EndPopup();
        }
        ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(),ImGuiCond_Appearing,{.5f,.5f});
        if (ImGui::BeginPopupModal("Remove account?",nullptr,ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
            ImGui::Text("Remove %s?", selected_.c_str());
            if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
            ImGui::SameLine(); if (ImGui::Button("Remove")) action([&] { app_->remove(selected_); selected_.clear(); ImGui::CloseCurrentPopup(); });
            error_popup();
            ImGui::EndPopup();
        }
        ImGui::PopStyleVar();
    }
public:
    Window(Application* app, bool choose, bool checking, float check_scale = 0, Path preview = {}) : choosing_(choose), checking_(checking), app_(app), preview_(std::move(preview)) {
        try {
        check(CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED),"Cannot initialize Windows imaging."); com_ = true;
        ImGui_ImplWin32_EnableDpiAwareness();
        WNDCLASSEXW klass{}; klass.cbSize = sizeof(klass); klass.style = CS_CLASSDC; klass.lpfnWndProc = procedure;
        klass.hInstance = instance_; klass.hCursor = LoadCursorW(nullptr,IDC_ARROW); klass.hIcon = LoadIconW(instance_,MAKEINTRESOURCEW(2)); klass.lpszClassName = L"KettleNative";
        if (!RegisterClassExW(&klass)) throw Error("Cannot register application window."); registered_ = true;
        const int width = choose ? 360 : 660, height = choose ? 170 : 400;
        hwnd_ = CreateWindowExW(WS_EX_APPWINDOW,klass.lpszClassName,L"Kettle",WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX,
                               (GetSystemMetrics(SM_CXSCREEN)-width)/2,(GetSystemMetrics(SM_CYSCREEN)-height)/2,width,height,nullptr,nullptr,instance_,this);
        if (!hwnd_) throw Error("Cannot create application window.");
        scale_ = ImGui_ImplWin32_GetDpiScaleForHwnd(hwnd_);
        if (checking_ && check_scale > 0) scale_ = check_scale;
        MONITORINFO monitor{}; monitor.cbSize = sizeof(monitor);
        if (!GetMonitorInfoW(MonitorFromWindow(hwnd_,MONITOR_DEFAULTTONEAREST),&monitor)) throw Error("Cannot locate monitor.");
        const int physical_width = static_cast<int>(width * scale_), physical_height = static_cast<int>(height * scale_);
        SetWindowPos(hwnd_,nullptr,monitor.rcWork.left+(monitor.rcWork.right-monitor.rcWork.left-physical_width)/2,
                     monitor.rcWork.top+(monitor.rcWork.bottom-monitor.rcWork.top-physical_height)/2,
                     physical_width,physical_height,SWP_NOZORDER | SWP_NOACTIVATE);
        DXGI_SWAP_CHAIN_DESC description{}; description.BufferCount = 2; description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; description.OutputWindow = hwnd_; description.SampleDesc.Count = 1;
        description.Windowed = TRUE; description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        check(D3D11CreateDeviceAndSwapChain(nullptr,checking ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&description,&swap_,&device_,nullptr,&context_),"Cannot initialize Direct3D 11.");
        render_target(); check(CoCreateInstance(CLSID_WICImagingFactory,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&imaging_)),"Cannot initialize image decoder.");
        D3D11_SAMPLER_DESC sampler{}; sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.ComparisonFunc = D3D11_COMPARISON_NEVER; sampler.MaxLOD = FLT_MAX;
        check(device_->CreateSamplerState(&sampler,&pixel_sampler_),"Cannot initialize pixel icon sampler.");
        for (int id = 101; id <= 108; ++id) icons_[id] = resource_texture(id);
        icons_[111] = resource_texture(111);
        IMGUI_CHECKVERSION(); ImGui::CreateContext(); imgui_ = true;
        auto& io = ImGui::GetIO(); io.IniFilename = nullptr; io.LogFilename = nullptr; io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        wchar_t windows[MAX_PATH]{}; GetWindowsDirectoryW(windows,MAX_PATH);
        const auto font = utf8((Path(windows)/L"Fonts"/L"segoeui.ttf").wstring());
        const auto resource = FindResourceW(instance_,MAKEINTRESOURCEW(110),RT_RCDATA);
        const auto font_size = SizeofResource(instance_,resource);
        auto* font_bytes = LockResource(LoadResource(instance_,resource));
        if (!resource || !font_size || !font_bytes) throw Error("Embedded Minecraft font is missing.");
        ImFontConfig primary; primary.FontDataOwnedByAtlas = false; primary.OversampleH = primary.OversampleV = 1; primary.PixelSnapH = true;
        strcpy_s(primary.Name,"Minecraft");
        font_ = io.Fonts->AddFontFromMemoryTTF(font_bytes,static_cast<int>(font_size),BodySize,&primary);
        if (!font_) throw Error("Cannot load Minecraft font.");
        ImFontConfig fallback; fallback.MergeMode = true;
        if (!io.Fonts->AddFontFromFileTTF(font.c_str(),BodySize,&fallback)) throw Error("Cannot load fallback glyphs.");
        ImGui::StyleColorsLight(); auto& style = ImGui::GetStyle();
        style.WindowRounding = 0; style.ChildRounding = 0; style.FrameRounding = 0; style.WindowBorderSize = 1;
        style.FrameBorderSize = 0; style.ScrollbarSize = 4; style.WindowPadding = {12,12}; style.ItemSpacing = {4,4}; style.FramePadding = {4,4};
        style.Colors[ImGuiCol_Text] = Ink; style.Colors[ImGuiCol_TextDisabled] = Muted;
        style.Colors[ImGuiCol_WindowBg] = White; style.Colors[ImGuiCol_PopupBg] = White; style.Colors[ImGuiCol_Border] = {.88f,.88f,.88f,1};
        style.Colors[ImGuiCol_Header] = {.91f,.91f,.91f,1}; style.Colors[ImGuiCol_HeaderHovered] = {.93f,.93f,.93f,1};
        style.Colors[ImGuiCol_HeaderActive] = {.88f,.88f,.88f,1}; style.Colors[ImGuiCol_Button] = {.94f,.94f,.94f,1};
        style.Colors[ImGuiCol_ButtonHovered] = {.89f,.89f,.89f,1}; style.Colors[ImGuiCol_ButtonActive] = {.85f,.85f,.85f,1};
        style.Colors[ImGuiCol_FrameBg] = {.96f,.96f,.96f,1}; style.Colors[ImGuiCol_CheckMark] = Ink;
        base_style_ = style;
        if (!ImGui_ImplWin32_Init(hwnd_)) throw Error("Cannot initialize window input."); platform_ = true;
        if (!ImGui_ImplDX11_Init(device_.Get(),context_.Get())) throw Error("Cannot initialize renderer."); renderer_ = true;
        if (app_) {
            app_->notify([this](std::string message,NoticeKind kind) { if (kind == NoticeKind::Error) report_error(std::move(message)); else toast(std::move(message)); });
            const auto window = hwnd_; app_->wake([window] { PostMessageW(window,WakeMessage,0,0); });
        }
        if (!checking_) ShowWindow(hwnd_,SW_SHOWNORMAL);
        } catch (...) { cleanup(); throw; }
    }
    ~Window() { cleanup(); }
private:
    void cleanup() noexcept {
        if (app_) { app_->notify({}); app_->wake({}); }
        if (tray_) { NOTIFYICONDATAW data{}; data.cbSize=sizeof(data); data.hWnd=hwnd_; data.uID=1; Shell_NotifyIconW(NIM_DELETE,&data); }
        if (renderer_) ImGui_ImplDX11_Shutdown();
        if (platform_) ImGui_ImplWin32_Shutdown();
        if (imgui_) ImGui::DestroyContext();
        icons_.clear(); avatar_.view.Reset(); imaging_.Reset(); pixel_sampler_.Reset(); target_.Reset(); swap_.Reset(); context_.Reset(); device_.Reset();
        if (hwnd_) DestroyWindow(hwnd_);
        if (registered_) UnregisterClassW(L"KettleNative",instance_);
        if (com_) CoUninitialize();
    }
public:
    int run() {
        int frames = 0;
        while (!done_) {
            MSG message{};
            while (PeekMessageW(&message,nullptr,0,0,PM_REMOVE)) {
                if (message.message == WM_QUIT) { done_ = true; break; }
                TranslateMessage(&message); DispatchMessageW(&message);
            }
            if (done_) break;
            if (app_) action([&] { app_->poll(); });
            if (!checking_ && (!IsWindowVisible(hwnd_) || IsIconic(hwnd_))) { MsgWaitForMultipleObjectsEx(0,nullptr,app_ ? app_->commit_delay() : INFINITE,QS_ALLINPUT,MWMO_INPUTAVAILABLE); continue; }
            if (resize_width_ && resize_height_) {
                context_->OMSetRenderTargets(0,nullptr,nullptr); target_.Reset();
                check(swap_->ResizeBuffers(0,resize_width_,resize_height_,DXGI_FORMAT_UNKNOWN,0),"Cannot resize display.");
                resize_width_ = resize_height_ = 0; render_target();
            }
            if (style_scale_ != scale_) { ImGui::GetStyle() = base_style_; ImGui::GetStyle().ScaleAllSizes(scale_); style_scale_ = scale_; }
            ImGui_ImplDX11_NewFrame(); ImGui_ImplWin32_NewFrame();
            // Deterministic animation/caret timing for the synthetic renderer.
            if (checking_) ImGui::GetIO().DeltaTime = 1.f / 60.f;
            ImGui::NewFrame();
            ImGui::SetNextWindowPos({0,0}); ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{0,0}); ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,0);
            ImGui::Begin("Kettle",nullptr,ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove);
            ImGui::PushFont(font_,BodySize * scale_); header();
            if (checking_) {
                auto* baked = font_->GetFontBaked(BodySize * scale_);
                const auto* narrow = baked->FindGlyphNoFallback('i');
                if (!narrow || narrow->SourceIdx != 0) throw Error("Minecraft font was not loaded as the primary face.");
                const float narrow_advance = narrow->AdvanceX;
                const auto* wide = baked->FindGlyphNoFallback('W');
                if (!wide || wide->SourceIdx != 0 || narrow_advance >= wide->AdvanceX) throw Error("Minecraft font metrics are incorrect.");
                if (!baked->FindGlyphNoFallback(0x0130)) throw Error("Fallback glyph coverage is missing.");
            }
            if (choosing_) chooser();
            else { update_projection(); sidebar(ImGui::GetWindowHeight()-32 * scale_); detail(ImGui::GetWindowHeight()-32 * scale_); more(); }
            if (checking_ && !choosing_ && ImGui::GetFrameCount() == 18) report_error("Could not import accounts.\n\n" + std::string(1200,'W') + "\n\nOriginal data was kept unchanged.");
            error_popup();
            if (checking_ && !choosing_ && ImGui::GetFrameCount() == 27 && (!errors_.empty() || error_owner_)) throw Error("Dismissed error dialog retained its modal state.");
            if (!toast_.empty() && std::chrono::steady_clock::now() < toast_until_) {
                const auto min = ImGui::GetWindowPos();
                label(toast_,{min.x + (SidebarWidth + 24) * scale_,min.y + ImGui::GetWindowHeight() - 96 * scale_},
                      {min.x + ImGui::GetWindowWidth() - 24 * scale_,min.y + ImGui::GetWindowHeight() - 64 * scale_},ImGui::GetColorU32(Muted));
            }
            ImGui::PopFont(); ImGui::End(); ImGui::PopStyleVar(2);
            ImGui::Render();
            if (!ImGui::GetDrawData() || ImGui::GetDrawData()->TotalVtxCount == 0) throw Error("Interface produced no draw data.");
            const float background[]{1,1,1,1}; auto* target=target_.Get(); context_->OMSetRenderTargets(1,&target,nullptr); context_->ClearRenderTargetView(target,background);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            if (checking_ && !preview_.empty() && (frames == 1 || (!choosing_ && (frames == 3 || frames == 10 || frames == 20 || frames == 95)))) {
                auto path = preview_; path += choosing_ ? L"-selector.png" : frames == 1 ? L"-accounts.png" : frames == 10 ? L"-error-nested.png" : frames == 20 ? L"-error-long.png" : frames == 95 ? L"-options-stable.png" : L"-options.png"; save_preview(path);
            }
            if (!checking_) check(swap_->Present(1,0),"Cannot present application window.");
            if (checking_ && ++frames == (choosing_ ? 4 : 96)) return 0;
            if (!checking_) {
                DWORD delay = app_ ? app_->commit_delay() : INFINITE;
                if (ImGui::GetIO().WantTextInput || ImGui::IsAnyItemActive() || ImGui::IsPopupOpen(nullptr,ImGuiPopupFlags_AnyPopupId)) delay = std::min<DWORD>(delay,50);
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(toast_until_ - std::chrono::steady_clock::now()).count();
                if (remaining > 0) delay = std::min<DWORD>(delay,static_cast<DWORD>(remaining + 1));
                MsgWaitForMultipleObjectsEx(0,nullptr,delay,QS_ALLINPUT,MWMO_INPUTAVAILABLE);
            }
        }
        if (checking_) throw Error("Hidden rendering ended before all frames were tested.");
        if (app_) app_->flush(); return choice_;
    }
};
}
int run_gui(Application* application, bool choose, bool check_mode, const Path& previews) {
    if (!check_mode) { Window window(application,choose,false); return window.run(); }
    GUID guid{}; if (FAILED(CoCreateGuid(&guid))) throw Error("Cannot create UI-check directory.");
    wchar_t suffix[40]{}; StringFromGUID2(guid,suffix,40);
    const auto directory = std::filesystem::temp_directory_path() / (std::wstring(L"kettle-ui-check-")+suffix);
    try {
        if (!previews.empty()) std::filesystem::create_directories(previews);
        {
            Application app(directory);
            const auto fixture = directory/L"fixture.json";
            write_json(fixture,Json{{"sample",Json{{"persona_name","L1HT"},{"steamid","76561198000000001"}}},
                                   {"descenders",Json{{"persona_name","Agjpqy"},{"steamid","76561198000000001"}}},
                                   {"fallback",Json{{"persona_name","İstanbul • Örnek"}}},
                                   {"long",Json{{"persona_name","WWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWW"}}},
                                   {"literal",Json{{"persona_name","L1HT##visible"}}}});
            app.import_file(fixture);
            for (const auto scale : {1.f,1.25f,1.5f,2.f}) {
                const auto prefix = previews.empty() ? Path{} : previews / wide("gui-" + std::to_string(static_cast<int>(scale * 100)));
                { Window chooser(nullptr,true,true,scale,prefix); chooser.run(); }
                { Window window(&app,false,true,scale,prefix); window.run(); }
            }
        }
        std::filesystem::remove_all(directory);
    } catch (...) { std::error_code ignored; std::filesystem::remove_all(directory,ignored); throw; }
    return 0;
}
}
