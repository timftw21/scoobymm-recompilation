#include "render.h"
#include "game_files.h"
#include "interface_upscaler.h"
#include "movie_filter.h"
#include "shaders.h"
#include "upscaler_model.h"
#include <SDL3/SDL.h>
#include <d3d11.h>
#include <d3d11sdklayers.h>
#include <dxgi1_5.h>
#ifdef _WIN32
#include <Windows.h>
#include <wincodec.h>
#else
#include "embedded.h"
#endif
#include "com_ptr.h"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <utility>

using Microsoft::WRL::ComPtr;
namespace xbox_native {
namespace {
void checked(HRESULT result, std::string_view operation) {
    if (FAILED(result)) throw std::runtime_error(std::format("{} failed: 0x{:08X}", operation, static_cast<unsigned>(result)));
}
// Guest images fit 4096 pixels. Windows and their captures can use the whole D3D11 range.
void extent(std::uint32_t width, std::uint32_t height, std::uint32_t limit = 4096) {
    if (!width || !height || width > limit || height > limit)
        throw std::runtime_error(std::format("Image dimensions must be 1..{}", limit));
}
Float4 color(std::uint32_t argb) {
    return {float((argb >> 16) & 255) / 255, float((argb >> 8) & 255) / 255,
            float(argb & 255) / 255, float(argb >> 24) / 255};
}
// DXGI reports adapter names as UTF-16 on Windows and as wchar_t (UTF-32) in DXVK.
std::string adapter_name(const WCHAR* text) {
    std::string result;
    for (; *text; ++text) {
        auto code = static_cast<std::uint32_t>(*text);
        if (sizeof(WCHAR) == 2 && code >= 0xD800 && code < 0xDC00 && text[1] >= 0xDC00 && text[1] < 0xE000)
            code = 0x10000 + ((code - 0xD800) << 10) + (static_cast<std::uint32_t>(*++text) - 0xDC00);
        if (code < 0x80) result += static_cast<char>(code);
        else if (code < 0x800) { result += static_cast<char>(0xC0 | code >> 6); result += static_cast<char>(0x80 | (code & 0x3F)); }
        else if (code < 0x10000) {
            result += static_cast<char>(0xE0 | code >> 12);
            result += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            result += static_cast<char>(0x80 | (code & 0x3F));
        } else {
            result += static_cast<char>(0xF0 | code >> 18);
            result += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
            result += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            result += static_cast<char>(0x80 | (code & 0x3F));
        }
    }
    return result;
}
#ifdef _WIN32
struct ComScope {
    HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComScope() { if (result != RPC_E_CHANGED_MODE) checked(result, "COM initialization"); }
    ~ComScope() { if (SUCCEEDED(result)) CoUninitialize(); }
};
ComPtr<IWICImagingFactory> image_factory() {
    ComPtr<IWICImagingFactory> factory;
    checked(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                            IID_PPV_ARGS(&factory)), "WIC factory");
    return factory;
}
#endif
void validate_fragment(const RenderState& state) {
    const auto count=state.combiner_control&255;
    if(count>8) throw std::runtime_error("Combiner stage count exceeds eight");
    if(state.alpha_test && (state.alpha_function<0x200 || state.alpha_function>0x207))
        throw std::runtime_error("Invalid alpha comparison function");
    const auto input=[](unsigned word,bool final) {
        const auto reg=word&15;
        if(!(reg<=5 || (reg>=8 && reg<=13) || (final && reg>=14)))
            throw std::runtime_error("Reserved combiner source register");
    };
    const auto output=[](unsigned word,unsigned allowed) {
        const auto flags=word>>12,mapping=flags&0x38;
        if(flags&~allowed || mapping==0x28 || mapping==0x38) throw std::runtime_error("Unsupported combiner output flags");
        for(unsigned shift:{0U,4U,8U}) {
            const auto reg=(word>>shift)&15;
            if(!(reg==0 || reg==4 || reg==5 || (reg>=8 && reg<=13)))
                throw std::runtime_error("Reserved combiner destination register");
        }
    };
    for(unsigned stage=0;stage<count;++stage) {
        for(unsigned shift:{0U,8U,16U,24U}) {input(state.color_inputs[stage]>>shift,false);input(state.alpha_inputs[stage]>>shift,false);}
        output(state.color_outputs[stage],0xFF);output(state.alpha_outputs[stage],0x3C);
    }
    if(state.final_inputs[0] || state.final_inputs[1]) {
        for(unsigned shift:{0U,8U,16U,24U}) input(state.final_inputs[0]>>shift,true);
        for(unsigned shift:{8U,16U,24U}) input(state.final_inputs[1]>>shift,true);
    }
    for(unsigned i=0;i<4;++i) {
        const auto mode=state.texture_modes[i];
        if(mode!=0 && mode!=1 && mode!=2 && mode!=3 && mode!=4 && mode!=5 && mode!=15 && mode!=16)
            throw std::runtime_error("Texture shader mode is not supported yet: "+hex32(mode));
        if(mode==5 && state.texture_clip[i]&~15U) throw std::runtime_error("Invalid texture clip-plane comparisons");
        if((mode==15 || mode==16) && state.texture_sources[i]>=i) throw std::runtime_error("Dependent texture must read an earlier stage");
    }
}
unsigned simple_combiner(const RenderState& s) {
    // These complete instruction patterns reduce exactly to vertex color or
    // color times texture. Other programs retain the general compiled shader.
    if(s.texture_modes[1] || s.texture_modes[2] || s.texture_modes[3]) return 4;
    const auto count=s.combiner_control&255;
    if(!count && !s.texture_modes[0] && s.final_inputs==std::array<std::uint32_t,2>{4,0x1400}) return 0;
    const bool direct=(!s.final_inputs[0] && !s.final_inputs[1]) ||
        (s.final_inputs[0]==12 && (s.final_inputs[1]&0xFFFFFF00U)==0x1C00);
    if(count!=1 || !direct || (s.color_outputs[0]!=0xC0 && s.color_outputs[0]!=0xC00) ||
       (s.alpha_outputs[0]!=0xC0 && s.alpha_outputs[0]!=0xC00)) return 4;
    if(!s.texture_modes[0] && s.color_inputs[0]==0x04200000 && s.alpha_inputs[0]==0x14200000) return 0;
    if((s.color_inputs[0]!=0x04080000 && s.color_inputs[0]!=0x08040000) ||
       (s.alpha_inputs[0]!=0x14180000 && s.alpha_inputs[0]!=0x18140000)) return 4;
    switch(s.texture_modes[0]) {case 1:return 1;case 3:return 2;case 2:return 3;default:return 4;}
}
D3D11_COMPARISON_FUNC comparison(std::uint32_t value) {
    if (value < 0x200 || value > 0x207) throw std::runtime_error("Invalid depth comparison function");
    return static_cast<D3D11_COMPARISON_FUNC>(value - 0x200 + 1);
}
D3D11_BLEND blend_factor(std::uint32_t value) {
    switch (value) {
    case 0: return D3D11_BLEND_ZERO; case 1: return D3D11_BLEND_ONE;
    case 0x300: return D3D11_BLEND_SRC_COLOR; case 0x301: return D3D11_BLEND_INV_SRC_COLOR;
    case 0x302: return D3D11_BLEND_SRC_ALPHA; case 0x303: return D3D11_BLEND_INV_SRC_ALPHA;
    case 0x304: return D3D11_BLEND_DEST_ALPHA; case 0x305: return D3D11_BLEND_INV_DEST_ALPHA;
    case 0x306: return D3D11_BLEND_DEST_COLOR; case 0x307: return D3D11_BLEND_INV_DEST_COLOR;
    case 0x308: return D3D11_BLEND_SRC_ALPHA_SAT;
    default: throw std::runtime_error("Unsupported blend factor: " + hex32(value));
    }
}
D3D11_BLEND alpha_blend_factor(D3D11_BLEND factor) {
    switch (factor) {
    case D3D11_BLEND_SRC_COLOR: return D3D11_BLEND_SRC_ALPHA;
    case D3D11_BLEND_INV_SRC_COLOR: return D3D11_BLEND_INV_SRC_ALPHA;
    case D3D11_BLEND_DEST_COLOR: return D3D11_BLEND_DEST_ALPHA;
    case D3D11_BLEND_INV_DEST_COLOR: return D3D11_BLEND_INV_DEST_ALPHA;
    // The source-alpha-saturate factor has alpha component one.
    case D3D11_BLEND_SRC_ALPHA_SAT: return D3D11_BLEND_ONE;
    default: return factor;
    }
}
D3D11_BLEND_OP blend_op(std::uint32_t value) {
    switch (value) {
    case 0x8006: return D3D11_BLEND_OP_ADD; case 0x8007: return D3D11_BLEND_OP_MIN;
    case 0x8008: return D3D11_BLEND_OP_MAX; case 0x800A: return D3D11_BLEND_OP_SUBTRACT;
    case 0x800B: return D3D11_BLEND_OP_REV_SUBTRACT;
    default: throw std::runtime_error("Unsupported blend equation");
    }
}
D3D11_TEXTURE_ADDRESS_MODE address_mode(unsigned value) {
    switch (value) {
    case 1: return D3D11_TEXTURE_ADDRESS_WRAP; case 2: return D3D11_TEXTURE_ADDRESS_MIRROR;
    case 3: return D3D11_TEXTURE_ADDRESS_CLAMP; case 4: return D3D11_TEXTURE_ADDRESS_BORDER;
    default: throw std::runtime_error("Unsupported texture address mode");
    }
}
D3D11_STENCIL_OP stencil_operation(std::uint32_t value) {
    switch(value) {
    case 0x1E00:return D3D11_STENCIL_OP_KEEP;
    case 0:return D3D11_STENCIL_OP_ZERO;
    case 0x1E01:return D3D11_STENCIL_OP_REPLACE;
    case 0x1E02:return D3D11_STENCIL_OP_INCR_SAT;
    case 0x1E03:return D3D11_STENCIL_OP_DECR_SAT;
    case 0x150A:return D3D11_STENCIL_OP_INVERT;
    case 0x8507:return D3D11_STENCIL_OP_INCR;
    case 0x8508:return D3D11_STENCIL_OP_DECR;
    default:throw std::runtime_error("Unsupported stencil operation");
    }
}
using PipelineKey = std::array<std::uint32_t, 38>;
PipelineKey pipeline_key(const RenderState& state) {
    PipelineKey key{};
    std::size_t i = 0;
    for (auto value : {std::uint32_t(state.blend), std::uint32_t(state.depth_test), std::uint32_t(state.depth_write),
         std::uint32_t(state.cull), std::uint32_t(state.front_ccw),
         state.depth_function, state.blend_source, state.blend_destination, state.blend_equation,
         state.cull_face, state.color_mask}) key[i++] = value;
    for (unsigned n = 0; n < 4; ++n) {
        // The same sampler can be cached while a texture stage is disabled.
        const auto filter=state.texture_filter[n];
        if (state.texture_modes[n] && (((filter >> 16) & 255) > 6 || ((filter >> 24) & 15) > 2))
            throw std::runtime_error("Unsupported NV097 convolution filter");
        for (auto value : {state.texture_address[n],filter,state.texture_lod[n],state.texture_border_color[n]}) key[i++] = value;
    }
    for(auto value : {std::uint32_t(state.stencil_test),state.stencil_test ? state.stencil_function : 0U,
        state.stencil_test ? state.stencil_read_mask : 0U,state.stencil_test ? state.stencil_write_mask : 0U,
        state.stencil_test ? state.stencil_fail : 0U,state.stencil_test ? state.stencil_depth_fail : 0U,
        state.stencil_test ? state.stencil_pass : 0U,std::uint32_t(state.polygon_offset),
        std::bit_cast<std::uint32_t>(state.polygon_offset_scale),std::bit_cast<std::uint32_t>(state.polygon_offset_bias),std::uint32_t(state.scissor_test)}) key[i++]=value;
    return key;
}
struct alignas(16) Constants {
    std::array<Float4, 8> factor0, factor1;
    Float4 final0, final1, fog, alpha;
    std::array<std::array<std::uint32_t,4>,8> combiners;
    std::array<std::array<std::uint32_t,4>,4> stages;
    std::array<std::uint32_t,4> controls;
};
struct alignas(16) ProgramUniforms {
    VertexConstants constants;
    Float4 viewport,fog;
    std::array<Float4,4> texture_scales;
    std::array<std::uint32_t,16> input_formats{};
    std::array<std::uint32_t,4> fixed_flags{};
    std::array<std::array<std::uint32_t,4>,4> fixed_texgen{};
    std::array<std::uint32_t,4> fixed_matrices{};
    float horizontal_scale = 1, horizontal_offset = 0;
    std::array<float,2> padding{};
};
struct AttributeFormat {DXGI_FORMAT native;unsigned bytes,fetched;};
AttributeFormat attribute_format(std::uint32_t format) {
    const unsigned type=format&15,size=(format>>4)&15;
    if(format==0x16) return {DXGI_FORMAT_R16G16_UNORM,4,4};
    if(format==0x72) return {DXGI_FORMAT_R32G32B32_FLOAT,12,12};
    if(format==0x40) return {DXGI_FORMAT_R8G8B8A8_UNORM,4,4};
    if(size<1 || size>4 || format&~255U) throw std::runtime_error("Invalid NV2A vertex format");
    constexpr DXGI_FORMAT floats[]={DXGI_FORMAT_R32_FLOAT,DXGI_FORMAT_R32G32_FLOAT,DXGI_FORMAT_R32G32B32_FLOAT,DXGI_FORMAT_R32G32B32A32_FLOAT};
    constexpr DXGI_FORMAT shorts[]={DXGI_FORMAT_R16_SNORM,DXGI_FORMAT_R16G16_SNORM,DXGI_FORMAT_R16G16B16A16_SNORM,DXGI_FORMAT_R16G16B16A16_SNORM};
    constexpr DXGI_FORMAT raw_shorts[]={DXGI_FORMAT_R16_UNORM,DXGI_FORMAT_R16G16_UNORM,DXGI_FORMAT_R16G16B16A16_UNORM,DXGI_FORMAT_R16G16B16A16_UNORM};
    constexpr DXGI_FORMAT bytes[]={DXGI_FORMAT_R8_UNORM,DXGI_FORMAT_R8G8_UNORM,DXGI_FORMAT_R8G8B8A8_UNORM,DXGI_FORMAT_R8G8B8A8_UNORM};
    switch(type) {
    case 1:return {shorts[size-1],size*2,(size==3?4:size)*2};
    case 2:return {floats[size-1],size*4,size*4};
    case 4:return {bytes[size-1],size,size==3?4:size};
    case 5:return {raw_shorts[size-1],size*2,(size==3?4:size)*2};
    default:throw std::runtime_error("Unsupported NV2A vertex format: "+hex32(format));
    }
}
}

void save_png(const Image& image, const std::filesystem::path& path) {
    extent(image.width, image.height, D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION);
    if (image.rgba.size() != std::size_t(image.width) * image.height * 4) throw std::runtime_error("Invalid RGBA image size");
    // Pixels that do not compress still encode to little more than their own size.
    const auto limit = image.rgba.size() + image.rgba.size() / 8 + 65536;
#ifndef _WIN32
    // SDL's PNG writer, through memory, so the new-file check of write_text still applies.
    struct Surface {
        SDL_Surface* value;
        ~Surface() { SDL_DestroySurface(value); }
    } surface{SDL_CreateSurfaceFrom(int(image.width), int(image.height), SDL_PIXELFORMAT_RGBA32,
                                    const_cast<std::byte*>(image.rgba.data()), int(image.width * 4))};
    struct Stream {
        SDL_IOStream* value = SDL_IOFromDynamicMem();
        ~Stream() { if (value) SDL_CloseIO(value); }
    } stream;
    if (!surface.value || !stream.value || !SDL_SavePNG_IO(surface.value, stream.value, false)) throw std::runtime_error(std::format("PNG encoding failed: {}", SDL_GetError()));
    const auto* bytes = static_cast<const char*>(SDL_GetPointerProperty(SDL_GetIOProperties(stream.value), SDL_PROP_IOSTREAM_DYNAMIC_MEMORY_POINTER, nullptr));
    const auto size = SDL_GetIOSize(stream.value);
    if (!bytes || size <= 0 || static_cast<std::uint64_t>(size) > limit) throw std::runtime_error("Encoded PNG exceeds limit");
    write_text(path, {bytes, static_cast<std::size_t>(size)});
    return;
#else
    ComScope scope;
    auto factory = image_factory();
    ComPtr<IStream> stream;
    checked(CreateStreamOnHGlobal(nullptr, TRUE, &stream), "PNG stream");
    ComPtr<IWICBitmapEncoder> encoder;
    checked(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder), "PNG encoder");
    checked(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache), "PNG initialization");
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> properties;
    checked(encoder->CreateNewFrame(&frame, &properties), "PNG frame");
    checked(frame->Initialize(properties.Get()), "PNG frame initialization");
    checked(frame->SetSize(image.width, image.height), "PNG dimensions");
    auto format = GUID_WICPixelFormat32bppBGRA;
    checked(frame->SetPixelFormat(&format), "PNG format");
    if (format != GUID_WICPixelFormat32bppBGRA && format != GUID_WICPixelFormat32bppRGBA)
        throw std::runtime_error("PNG encoder cannot preserve RGBA channels");
    ComPtr<IWICBitmap> bitmap;
    checked(factory->CreateBitmapFromMemory(image.width,image.height,GUID_WICPixelFormat32bppRGBA,
        image.width*4,static_cast<UINT>(image.rgba.size()),
        reinterpret_cast<BYTE*>(const_cast<std::byte*>(image.rgba.data())),&bitmap), "PNG source bitmap");
    ComPtr<IWICFormatConverter> converter;
    checked(factory->CreateFormatConverter(&converter), "PNG format converter");
    checked(converter->Initialize(bitmap.Get(),format,WICBitmapDitherTypeNone,nullptr,0,
                                  WICBitmapPaletteTypeCustom), "PNG channel conversion");
    checked(frame->WriteSource(converter.Get(),nullptr), "PNG pixels");
    checked(frame->Commit(), "PNG frame commit");
    checked(encoder->Commit(), "PNG commit");
    STATSTG info{};
    checked(stream->Stat(&info, STATFLAG_NONAME), "PNG stream size");
    if (info.cbSize.QuadPart > limit) throw std::runtime_error("Encoded PNG exceeds limit");
    HGLOBAL handle;
    checked(GetHGlobalFromStream(stream.Get(), &handle), "PNG stream memory");
    const auto bytes = static_cast<const char*>(GlobalLock(handle));
    if (!bytes) throw std::runtime_error("Cannot lock PNG stream");
    try { write_text(path, {bytes, static_cast<std::size_t>(info.cbSize.QuadPart)}); }
    catch (...) { GlobalUnlock(handle); throw; }
    GlobalUnlock(handle);
#endif
}
struct Renderer::Impl {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    std::array<ComPtr<ID3D11PixelShader>,4> simple_combiners;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11VertexShader> vs;
    std::array<ComPtr<ID3D11PixelShader>,9> combiners;
    std::array<ComPtr<ID3D11VertexShader>,7> fixed_vertices;
    std::array<Bytes,7> fixed_signatures;
    std::array<ComPtr<ID3D11InputLayout>,7> fixed_layouts;
    ComPtr<ID3D11InputLayout> layout;
    ComPtr<ID3D11Buffer> vertices, index_buffer, factor_buffer, program_constants;
    std::optional<Constants> uploaded_factors;
    std::optional<ProgramUniforms> uploaded_program;
    ComPtr<ID3D11Buffer> launch_constants, launch_inputs, launch_readback;
    ComPtr<ID3D11UnorderedAccessView> launch_output;
    ComPtr<ID3D11ShaderResourceView> launch_input;
    struct Timing {ComPtr<ID3D11Query> timer,start,finish;bool pending=false;std::uint64_t frame=0;};
    std::array<Timing,8> timings;
    unsigned timing_index=8;
    std::uint64_t frame_id=0,latest_timing=0;
    ComPtr<ID3D11InfoQueue> info;
    // Surfaces hold scale-by-scale host pixels for each guest pixel. Sampling,
    // copies and readback use the single-sampled resolved image.
    struct ColorImage {
        ComPtr<ID3D11Texture2D> color,resolved; // The same texture when single-sampled.
        ComPtr<ID3D11RenderTargetView> target;
        ComPtr<ID3D11ShaderResourceView> view;
        DXGI_FORMAT format{};
        UINT samples=1;
        bool dirty=false;
    };
    struct FrameTarget {
        std::uint32_t width,height; // Guest pixels.
        SurfaceColor color_format=SurfaceColor::rgba8;
        SurfaceDepth depth_format=SurfaceDepth::z24s8;
        std::shared_ptr<ColorImage> image; // Shared by surfaces that alias one color buffer.
        ComPtr<ID3D11Texture2D> depth;
        ComPtr<ID3D11DepthStencilView> depth_view;
    };
    std::map<std::uint32_t,FrameTarget> targets;
    std::vector<ColorImage*> target_images{nullptr}; // Indexed by texture id.
    std::uint32_t current_target=0;
    ColorImage* current_image=nullptr;
    std::size_t target_bytes=0;
    UINT scale=1,samples=1,samples565=1,sample_limit=1,sample_limit565=1,anisotropy=1;
    bool fxaa=false;
    RenderEnhancements requested,last_request;
    std::string enhancement_error;
    ComPtr<ID3D11Texture2D> readback_staging;
    ComPtr<ID3D11PixelShader> blit_ps,fxaa_ps;
    ComPtr<ID3D11Buffer> blit_constants;
    ComPtr<ID3D11GeometryShader> line_gs;
    ComPtr<ID3D11Buffer> line_constants;
    std::array<std::uint32_t,2> line_surface{};
    bool geometry_bound=false;
#ifdef _WIN32
    HWND window=nullptr;
#else
    SDL_Window* window=nullptr;
#endif
    ComPtr<IDXGISwapChain1> swapchain;
    UINT swapchain_flags{};
    ComPtr<ID3D11RenderTargetView> window_view;
    ComPtr<ID3D11ShaderResourceView> window_icon;
    ComPtr<ID3D11VertexShader> display_vs;
    ComPtr<ID3D11PixelShader> display_ps;
    ComPtr<ID3D11PixelShader> movie_display_ps;
    ComPtr<ID3D11Texture1D> display_gamma;
    ComPtr<ID3D11ShaderResourceView> display_gamma_view;
    struct VideoTexture {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> view;
        ComPtr<ID3D11RenderTargetView> target;
        UINT width{}, height{};
        DXGI_FORMAT format{};
        void resize(ID3D11Device* device, UINT w, UINT h, DXGI_FORMAT image_format, bool renderable, bool mipmaps=false) {
            if (width == w && height == h && format == image_format) return;
            format = image_format;
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width=w; desc.Height=h; desc.MipLevels=mipmaps ? 0 : 1; desc.ArraySize=1;
            desc.MiscFlags=mipmaps ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0;
            desc.Format=format; desc.SampleDesc.Count=1;
            desc.BindFlags=D3D11_BIND_SHADER_RESOURCE | (renderable ? D3D11_BIND_RENDER_TARGET : 0);
            checked(device->CreateTexture2D(&desc,nullptr,texture.ReleaseAndGetAddressOf()),"Video texture");
            checked(device->CreateShaderResourceView(texture.Get(),nullptr,view.ReleaseAndGetAddressOf()),"Video texture view");
            if (renderable) checked(device->CreateRenderTargetView(texture.Get(),nullptr,target.ReleaseAndGetAddressOf()),"Video composition target");
            width=w; height=h;
        }
    } video_pairs, video_composite, native_copy, fxaa_image;
    ComPtr<ID3D11PixelShader> video_ps;
    ComPtr<ID3D11PixelShader> movie_deblock_ps;
    MovieFilter movie_filter;
    ComPtr<ID3D11Buffer> video_constants;
    ComPtr<ID3D11SamplerState> display_sampler;
    ComPtr<ID3D11RasterizerState> display_raster;
    ComPtr<ID3D11DepthStencilState> display_depth;
    ComPtr<ID3D11VertexShader> clear_vs;
    ComPtr<ID3D11PixelShader> clear_ps;
    ComPtr<ID3D11Buffer> clear_constants;
    ComPtr<ID3D11RasterizerState> clear_raster;
    std::array<ComPtr<ID3D11BlendState>,16> clear_blends;
    std::array<ComPtr<ID3D11DepthStencilState>,4> clear_depths;
    std::uint32_t window_width=0,window_height=0;
    bool displaying=false;
    struct Pipeline {
        std::uint64_t last_use{};
        ComPtr<ID3D11BlendState> blend;
        ComPtr<ID3D11DepthStencilState> depth;
        ComPtr<ID3D11RasterizerState> raster;
        std::array<ComPtr<ID3D11SamplerState>, 4> samplers;
        std::array<D3D11_SAMPLER_DESC, 4> filters{}; // As the game configured them.
    };
    std::map<PipelineKey, Pipeline> pipelines;
    std::uint64_t pipeline_use{};
    const Pipeline& pipeline_for(const RenderState&);
    struct DrawBindings {
        const Pipeline* pipeline{};
        ID3D11InputLayout* layout{};
        ID3D11VertexShader* vertex{};
        ID3D11Buffer* tokens{};
        ID3D11PixelShader* pixel{};
        D3D11_PRIMITIVE_TOPOLOGY topology{};
        std::array<ID3D11ShaderResourceView*,12> textures{};
        bool hud_preview_bound=false;
        UINT stencil_reference{};
        ID3D11GeometryShader* geometry{};
    } bound;
    struct Program {
        bool launch;
        ComPtr<ID3D11Buffer> tokens;
        ComPtr<ID3D11VertexShader> vertex;
        ComPtr<ID3D11ComputeShader> compute;
        ComPtr<ID3D11InputLayout> layout;
        Bytes signature;
        bool fixed=false;
        FixedTransform fixed_key{};
    };
    std::vector<Program> programs;
    std::array<std::map<VertexProgram,std::uint32_t>,2> program_ids;
    ComPtr<ID3D11VertexShader> token_vertex;
    ComPtr<ID3D11ComputeShader> token_launch;
    ComPtr<ID3D11InputLayout> token_layout;
    struct StreamLayout {
        std::uint32_t program;
        VertexLayout attributes;
        ComPtr<ID3D11InputLayout> native;
        std::array<unsigned,16> required{}, fetched{}, input_formats{};
        unsigned stream_count{};
    };
    std::vector<StreamLayout> stream_layouts;
    struct StreamDraw {const StreamLayout& layout;std::span<const VertexStream> streams;const ProgramVertex& current;};
    std::vector<ComPtr<ID3D11ShaderResourceView>> textures{1};
    std::vector<unsigned> texture_dimensions{0};
    std::vector<std::uint32_t> converted;
    std::string adapter;
    std::uint32_t width, height;
    RenderStats stats;
    std::size_t texture_bytes = 0;
    std::map<unsigned,std::size_t> uploaded_bytes;
    std::vector<unsigned> free_textures;
    // Upscaled HUD. Marked textures name their content; finished enlargements
    // are kept by content, so artwork reloaded into new allocations reuses
    // them, and replace the texture's view when drawn. hud_factor is 0 when off.
    std::unique_ptr<InterfaceUpscaler> upscaler;
    ComPtr<ID3D11PixelShader> hud_preview;
    UINT hud_factor = 0;
    struct Enlargement {
        ComPtr<ID3D11ShaderResourceView> view;
        std::size_t bytes;
        std::uint64_t used;
        std::chrono::steady_clock::time_point ready;
    };
    std::map<std::uint64_t, Enlargement> enlargements;
    std::size_t enlarged_bytes = 0;
    static constexpr std::size_t enlarged_capacity = 256 * 1024 * 1024;
    // Map nodes are stable. Link uploaded texture IDs once, and unlink them on eviction.
    struct HudTexture { std::uint64_t content{}; Enlargement* art{}; };
    std::vector<HudTexture> hud_textures = std::vector<HudTexture>(1);
    std::vector<std::array<std::uint32_t,2>> texture_sizes = std::vector<std::array<std::uint32_t,2>>(1); // Uploaded 2D textures.
    std::uint64_t presented = 0;
    std::chrono::steady_clock::time_point last_present{};
    double present_interval_ms = 1000.0 / 60;
    // Bounded disk cache of finished enlargements by content and factor, so
    // artwork seen in an earlier session is enlarged on its first frame. Each
    // file holds level 0 (RGBA8) after a header; mips are regenerated on load.
    // Writes copy to a staging texture and complete without waiting.
    std::filesystem::path hud_disk;
    static constexpr std::uintmax_t hud_disk_limit = 512ULL * 1024 * 1024;
    std::uintmax_t hud_disk_bytes = 0;
    struct HudDiskHeader {
        char magic[8]; std::uint32_t version, factor, width, height, network; std::uint8_t model[32];
    };
    static_assert(sizeof(HudDiskHeader) == 60);
    struct HudSave { ComPtr<ID3D11Texture2D> staging; std::filesystem::path path; HudDiskHeader header; };
    std::vector<HudSave> hud_saves;
    void add_enlargement(std::uint64_t content, ComPtr<ID3D11ShaderResourceView> view, std::size_t bytes, bool refine = false);
    std::filesystem::path hud_disk_path(std::uint64_t content) const;
    HudDiskHeader hud_disk_header(unsigned width, unsigned height, bool network) const;
    bool load_enlargement(std::uint64_t content, unsigned width, unsigned height);
    void save_enlargement(std::uint64_t content, const InterfaceUpscaler::Result&);
    void write_hud_saves(bool wait);
    void prune_hud_disk(std::uintmax_t target);
    unsigned store_texture(ComPtr<ID3D11ShaderResourceView> view, unsigned dimension, ColorImage* image = nullptr) {
        if (free_textures.empty()) {
            textures.push_back(std::move(view));
            texture_dimensions.push_back(dimension);
            target_images.push_back(image);
            hud_textures.emplace_back();
            texture_sizes.push_back({});
            return static_cast<unsigned>(textures.size() - 1);
        }
        const auto id = free_textures.back();
        free_textures.pop_back();
        textures[id] = std::move(view);
        texture_dimensions[id] = dimension;
        target_images[id] = image;
        hud_textures[id] = {};
        texture_sizes[id] = {};
        return id;
    }
    ID3D11ShaderResourceView* sampled_view(unsigned id, unsigned& flags,ID3D11ShaderResourceView*& refinement) {
        if (hud_textures[id].content) {
            if (auto* cached=hud_textures[id].art) {
                auto& art=*cached;
                art.used=presented;
                if(art.ready!=std::chrono::steady_clock::time_point{}) {
                    const double elapsed=std::chrono::duration<double>(last_present-art.ready).count();
                    if(elapsed<0.1) {
                        refinement=art.view.Get();
                        flags|=4u | (static_cast<unsigned>(255*std::clamp(elapsed/0.1,0.,1.))<<8);
                        return textures[id].Get();
                    }
                    art.ready={};
                }
                return art.view.Get();
            }
            flags|=4u; // Reconstruct from the original on the very first draw.
        }
        return textures[id].Get();
    }
    void configure_hud();
    void finish_enlargements(double target_ms);
    bool recording = false, ended = false;
    static constexpr UINT max_vertices = 32768, max_indices = max_vertices * 6;
    // Packed draws prepend current attribute values and align each of 16 streams.
    static constexpr UINT vertex_capacity = (max_vertices + 1) * sizeof(ProgramVertex) + 16 * 16;
    static constexpr UINT index_capacity = max_indices * sizeof(std::uint32_t);
    UINT vertex_cursor = vertex_capacity, index_cursor = index_capacity;

    // Append disjoint draws to one dynamic buffer until it fills. DISCARD on
    // wrap lets D3D retain any storage that earlier draws still consume.
    std::byte* map_append(ID3D11Buffer* buffer, UINT capacity, UINT& cursor, UINT size, UINT& offset) {
        if (!size || size > capacity) throw std::runtime_error("Draw upload exceeds its buffer");
        offset = (cursor + 15) & ~15U;
        if (size > capacity - offset) offset = 0;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        checked(context->Map(buffer,0,offset ? D3D11_MAP_WRITE_NO_OVERWRITE : D3D11_MAP_WRITE_DISCARD,0,&mapped),"Draw buffer map");
        cursor = offset + size;
        return static_cast<std::byte*>(mapped.pData) + offset;
    }
    Bytes shader(ShaderKind kind,const VertexProgram* program=nullptr) {
        const auto result=shader_binary(kind,program);stats.shader_compilations+=result.compiled;return result.bytes;
    }
    Impl(std::uint32_t w, std::uint32_t h, bool warp, bool debug) : width(w), height(h) {
#ifndef _WIN32
        // DXVK Native presents through the same SDL3 windows as the game.
        if (warp) throw std::runtime_error("WARP is Windows-only; use a Vulkan software driver on Linux.");
        if (debug) throw std::runtime_error("The D3D11 debug layer is Windows-only.");
        SDL_setenv_unsafe("DXVK_WSI_DRIVER", "SDL3", 1);
#endif
        extent(w, h);
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL level;
        const UINT flags = D3D11_CREATE_DEVICE_SINGLETHREADED | (debug ? D3D11_CREATE_DEVICE_DEBUG : 0);
        checked(D3D11CreateDevice(nullptr, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE,
                                  nullptr, flags, levels, 1, D3D11_SDK_VERSION, &device, &level, &context), "D3D11 device");
        ComPtr<IDXGIDevice> dxgi;
        checked(device.As(&dxgi), "DXGI device");
        ComPtr<IDXGIAdapter> gpu;
        checked(dxgi->GetAdapter(&gpu), "DXGI adapter");
        DXGI_ADAPTER_DESC description{};
        checked(gpu->GetDesc(&description), "Adapter description");
        adapter = adapter_name(description.Description);
        if (debug) checked(device.As(&info), "D3D11 debug queue");
        const auto supported = [&](std::initializer_list<DXGI_FORMAT> formats) {
            UINT best = 1;
            for (UINT count = 2; count <= 8; count *= 2) {
                for (const auto format : formats) {
                    UINT quality = 0;
                    if (FAILED(device->CheckMultisampleQualityLevels(format, count, &quality)) || !quality) return best;
                }
                best = count;
            }
            return best;
        };
        sample_limit = supported({DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D16_UNORM});
        sample_limit565 = std::min(sample_limit, supported({DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D16_UNORM}));
        resize(w,h);
        const auto code = shader(ShaderKind::passthrough);
        checked(device->CreateVertexShader(code.data(),code.size(),nullptr,&vs), "Vertex shader");
        const D3D11_INPUT_ELEMENT_DESC inputs[] = {
            {"POSITION",0,DXGI_FORMAT_R32G32B32A32_FLOAT,0,0,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"COLOR",0,DXGI_FORMAT_R32G32B32A32_FLOAT,0,16,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"COLOR",1,DXGI_FORMAT_R32G32B32A32_FLOAT,0,32,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"TEXCOORD",0,DXGI_FORMAT_R32G32B32A32_FLOAT,0,48,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"TEXCOORD",1,DXGI_FORMAT_R32G32B32A32_FLOAT,0,64,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"TEXCOORD",2,DXGI_FORMAT_R32G32B32A32_FLOAT,0,80,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"TEXCOORD",3,DXGI_FORMAT_R32G32B32A32_FLOAT,0,96,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"TEXCOORD",4,DXGI_FORMAT_R32_FLOAT,0,112,D3D11_INPUT_PER_VERTEX_DATA,0}};
        static_assert(sizeof(Vertex) == 116);
        checked(device->CreateInputLayout(inputs, static_cast<UINT>(std::size(inputs)), code.data(),code.size(), &layout), "Vertex layout");
        for(unsigned i=0;i<combiners.size();++i) {
            const auto pixel=shader(ShaderKind(unsigned(ShaderKind::combiner0)+i));
            checked(device->CreatePixelShader(pixel.data(),pixel.size(),nullptr,&combiners[i]),"Combiner shader");
        }
        for(unsigned i=0;i<simple_combiners.size();++i) {
            const auto pixel=shader(ShaderKind(unsigned(ShaderKind::color)+i));
            checked(device->CreatePixelShader(pixel.data(),pixel.size(),nullptr,&simple_combiners[i]),"Simple combiner shader");
        }
        std::array<D3D11_INPUT_ELEMENT_DESC,16> program_inputs{};
        for(unsigned i=0;i<program_inputs.size();++i)
            program_inputs[i]={"TEXCOORD",i,DXGI_FORMAT_R32G32B32A32_FLOAT,0,i*16,D3D11_INPUT_PER_VERTEX_DATA,0};
        const auto token_code = shader(ShaderKind::vertex), launch_code = shader(ShaderKind::launch);
        checked(device->CreateVertexShader(token_code.data(),token_code.size(),nullptr,&token_vertex),"General vertex transform");
        checked(device->CreateComputeShader(launch_code.data(),launch_code.size(),nullptr,&token_launch),"General transform launch");
        checked(device->CreateInputLayout(program_inputs.data(),16,token_code.data(),token_code.size(),&token_layout),"General transform layout");
        for(unsigned i=0;i<fixed_vertices.size();++i) {
            const auto fixed=shader(ShaderKind(unsigned(ShaderKind::fixed0)+i));fixed_signatures[i]=fixed;
            checked(device->CreateVertexShader(fixed.data(),fixed.size(),nullptr,&fixed_vertices[i]),"Fixed transform shader");
            checked(device->CreateInputLayout(program_inputs.data(),16,fixed.data(),fixed.size(),&fixed_layouts[i]),"Fixed transform layout");
        }
        const auto buffer = [&](UINT bytes, UINT bind, ComPtr<ID3D11Buffer>& output) {
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = bytes; desc.Usage = D3D11_USAGE_DYNAMIC;
            desc.BindFlags = bind; desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            checked(device->CreateBuffer(&desc, nullptr, &output), "Dynamic buffer");
        };
        buffer(vertex_capacity, D3D11_BIND_VERTEX_BUFFER, vertices);
        buffer(index_capacity, D3D11_BIND_INDEX_BUFFER, index_buffer);
        buffer(sizeof(Constants), D3D11_BIND_CONSTANT_BUFFER, factor_buffer);
        buffer(sizeof(ProgramUniforms),D3D11_BIND_CONSTANT_BUFFER,program_constants);
        buffer(32,D3D11_BIND_CONSTANT_BUFFER,clear_constants);
        converted.reserve(max_indices);
        for(auto& timing:timings) {
            D3D11_QUERY_DESC query{D3D11_QUERY_TIMESTAMP_DISJOINT,0};
            checked(device->CreateQuery(&query,&timing.timer),"GPU timer");query.Query=D3D11_QUERY_TIMESTAMP;
            checked(device->CreateQuery(&query,&timing.start),"GPU start timestamp");
            checked(device->CreateQuery(&query,&timing.finish),"GPU end timestamp");
        }
        const auto clear_vertex=shader(ShaderKind::clear_vertex),clear_pixel=shader(ShaderKind::clear_pixel);
        checked(device->CreateVertexShader(clear_vertex.data(),clear_vertex.size(),nullptr,&clear_vs),"Clear vertex shader");
        checked(device->CreatePixelShader(clear_pixel.data(),clear_pixel.size(),nullptr,&clear_ps),"Clear pixel shader");
        for(unsigned mask=0;mask<clear_blends.size();++mask) {
            D3D11_BLEND_DESC desc{};auto& output=desc.RenderTarget[0];
            output.RenderTargetWriteMask=static_cast<UINT8>(mask);
            output.SrcBlend=output.SrcBlendAlpha=D3D11_BLEND_ONE;
            output.DestBlend=output.DestBlendAlpha=D3D11_BLEND_ZERO;
            output.BlendOp=output.BlendOpAlpha=D3D11_BLEND_OP_ADD;
            checked(device->CreateBlendState(&desc,&clear_blends[mask]),"Clear channel mask");
        }
        for(unsigned mask=0;mask<clear_depths.size();++mask) {
            D3D11_DEPTH_STENCIL_DESC desc{};
            desc.DepthEnable=(mask&1)!=0;desc.DepthWriteMask=mask&1?D3D11_DEPTH_WRITE_MASK_ALL:D3D11_DEPTH_WRITE_MASK_ZERO;
            desc.DepthFunc=D3D11_COMPARISON_ALWAYS;desc.StencilEnable=(mask&2)!=0;
            desc.StencilReadMask=desc.StencilWriteMask=255;
            desc.FrontFace=desc.BackFace={D3D11_STENCIL_OP_REPLACE,D3D11_STENCIL_OP_REPLACE,D3D11_STENCIL_OP_REPLACE,D3D11_COMPARISON_ALWAYS};
            checked(device->CreateDepthStencilState(&desc,&clear_depths[mask]),"Clear depth/stencil mask");
        }
        D3D11_RASTERIZER_DESC clear_desc{};clear_desc.FillMode=D3D11_FILL_SOLID;clear_desc.CullMode=D3D11_CULL_NONE;
        clear_desc.DepthClipEnable=clear_desc.ScissorEnable=TRUE;
        checked(device->CreateRasterizerState(&clear_desc,&clear_raster),"Clear rectangle state");
        const auto display_vertex=shader(ShaderKind::display_vertex),blit=shader(ShaderKind::blit_pixel),fxaa_pixel=shader(ShaderKind::fxaa_pixel);
        checked(device->CreateVertexShader(display_vertex.data(),display_vertex.size(),nullptr,&display_vs),"Display vertex shader");
        checked(device->CreatePixelShader(blit.data(),blit.size(),nullptr,&blit_ps),"Image copy shader");
        checked(device->CreatePixelShader(fxaa_pixel.data(),fxaa_pixel.size(),nullptr,&fxaa_ps),"FXAA shader");
        D3D11_BUFFER_DESC parameters{};parameters.ByteWidth=16;parameters.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
        checked(device->CreateBuffer(&parameters,nullptr,&blit_constants),"Image copy parameters");
        checked(device->CreateBuffer(&parameters,nullptr,&line_constants),"Line width parameters");
        const auto line=shader(ShaderKind::line_geometry);
        checked(device->CreateGeometryShader(line.data(),line.size(),nullptr,&line_gs),"Line geometry shader");
        D3D11_SAMPLER_DESC sampler{};sampler.Filter=D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU=sampler.AddressV=sampler.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP;sampler.MaxLOD=D3D11_FLOAT32_MAX;
        sampler.ComparisonFunc=D3D11_COMPARISON_ALWAYS;
        checked(device->CreateSamplerState(&sampler,&display_sampler),"Display sampler");
    }
    // Draw a single-sampled image into a color target independently of the
    // game's pipeline state. Later draws rebind everything they need.
    void blit(ID3D11RenderTargetView* output,ID3D11ShaderResourceView* input,const D3D11_VIEWPORT& viewport,
              const D3D11_RECT& scissor,std::array<std::int32_t,4> parameters={},ID3D11PixelShader* pixel=nullptr) {
        unbind_textures();
        context->OMSetRenderTargets(1,&output,nullptr);
        context->RSSetViewports(1,&viewport);context->RSSetScissorRects(1,&scissor);context->RSSetState(clear_raster.Get());
        context->OMSetBlendState(clear_blends[15].Get(),nullptr,UINT_MAX);
        context->OMSetDepthStencilState(clear_depths[0].Get(),0);
        context->IASetInputLayout(nullptr);context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(display_vs.Get(),nullptr,0);context->PSSetShader(pixel?pixel:blit_ps.Get(),nullptr,0);
        context->UpdateSubresource(blit_constants.Get(),0,nullptr,parameters.data(),0,0);
        auto constants=blit_constants.Get();auto sampler=display_sampler.Get();
        context->PSSetConstantBuffers(0,1,&constants);context->PSSetSamplers(0,1,&sampler);
        context->PSSetShaderResources(0,1,&input);
        context->Draw(3,0);
        unbind_textures();context->OMSetRenderTargets(0,nullptr,nullptr);
    }
    void resolve(ColorImage& image) {
        if(image.dirty && image.samples>1) context->ResolveSubresource(image.resolved.Get(),0,image.color.Get(),0,image.format);
        image.dirty=false;
    }
    // Copy host pixels between color images of one format.
    // Xbox screen-space geometry places edges on guest pixel centers, where
    // the fill rule decides coverage. Shift geometry so the first host pixel
    // of each scale-by-scale block samples the guest center: every block is
    // then covered exactly when the guest pixel is covered at 1x.
    float center_offset() const {return float(scale-1)/float(2*scale);}
    void copy_image(ColorImage& output,ColorImage& input,UINT sx,UINT sy,UINT dx,UINT dy,UINT w,UINT h) {
        if(output.samples==1 && input.samples==1) {
            const D3D11_BOX region{sx,sy,0,sx+w,sy+h,1};
            if(&input==&output) {
                D3D11_TEXTURE2D_DESC description{};input.color->GetDesc(&description);
                description.Width=w;description.Height=h;description.BindFlags=0;
                ComPtr<ID3D11Texture2D> temporary;
                checked(device->CreateTexture2D(&description,nullptr,&temporary),"Overlapping image copy");
                context->CopySubresourceRegion(temporary.Get(),0,0,0,0,input.color.Get(),0,&region);
                context->CopySubresourceRegion(output.color.Get(),0,dx,dy,0,temporary.Get(),0,nullptr);
            } else context->CopySubresourceRegion(output.color.Get(),0,dx,dy,0,input.color.Get(),0,&region);
        } else {
            // Partial multisampled copies are not available. Draw the resolved
            // source; an overlapping copy reads the resolve, not the target.
            resolve(input);
            D3D11_TEXTURE2D_DESC description{};output.color->GetDesc(&description);
            blit(output.target.Get(),input.view.Get(),{0,0,float(description.Width),float(description.Height),0,1},
                {LONG(dx),LONG(dy),LONG(dx+w),LONG(dy+h)},{std::int32_t(sx)-std::int32_t(dx),std::int32_t(sy)-std::int32_t(dy),1,0});
        }
        output.dirty=true;
    }
    // A single-sampled image of a target at guest resolution.
    std::pair<ID3D11Texture2D*,ID3D11ShaderResourceView*> native_image(const FrameTarget& target) {
        auto& image=*target.image;
        resolve(image);
        if(scale==1) return {image.resolved.Get(),image.view.Get()};
        native_copy.resize(device.Get(),target.width,target.height,image.format,true);
        blit(native_copy.target.Get(),image.view.Get(),{0,0,float(target.width),float(target.height),0,1},
            {0,0,LONG(target.width),LONG(target.height)},{0,0,std::int32_t(scale),0});
        return {native_copy.texture.Get(),native_copy.view.Get()};
    }
    D3D11_SAMPLER_DESC enhanced(D3D11_SAMPLER_DESC sampler) const {
        // Raise anisotropy only where the game filters both minified and
        // magnified texels; point-sampled images keep their exact texels.
        if(anisotropy>1 && D3D11_DECODE_MIN_FILTER(sampler.Filter)==D3D11_FILTER_TYPE_LINEAR &&
           D3D11_DECODE_MAG_FILTER(sampler.Filter)==D3D11_FILTER_TYPE_LINEAR) {
            sampler.Filter=D3D11_FILTER_ANISOTROPIC;
            sampler.MaxAnisotropy=std::max<UINT>(sampler.MaxAnisotropy,anisotropy);
        }
        return sampler;
    }
    void apply_enhancements();
    void collect_timings() {
        for(auto& timing:timings) if(timing.pending) {
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT result{};UINT64 start=0,finish=0;
            const auto status=context->GetData(timing.timer.Get(),&result,sizeof(result),D3D11_ASYNC_GETDATA_DONOTFLUSH);
            checked(status,"GPU timing query");
            if(status!=S_OK) continue;
            const auto first=context->GetData(timing.start.Get(),&start,sizeof(start),D3D11_ASYNC_GETDATA_DONOTFLUSH);
            const auto last=context->GetData(timing.finish.Get(),&finish,sizeof(finish),D3D11_ASYNC_GETDATA_DONOTFLUSH);
            checked(first,"GPU start query");checked(last,"GPU finish query");
            if(first!=S_OK || last!=S_OK) continue;
            timing.pending=false;
            if(!result.Disjoint && result.Frequency && timing.frame>=latest_timing) {
                stats.gpu_ms=double(finish-start)*1000/double(result.Frequency);stats.gpu_timing_valid=true;latest_timing=timing.frame;
            }
        }
    }
    void draw(const RenderState&, Bytes, std::size_t, std::span<const std::uint32_t>,
              const Program* = nullptr, ProgramUniforms* = nullptr,const StreamDraw* = nullptr);
    FrameTarget make_target(std::uint32_t w,std::uint32_t h,SurfaceColor color_format=SurfaceColor::rgba8,
                           SurfaceDepth depth_format=SurfaceDepth::z24s8,const FrameTarget* shared=nullptr,bool presentation=false) {
        extent(w,h);
        if(std::max(w,h)*scale>D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
            throw std::runtime_error("The internal resolution exceeds the graphics adapter's surface limit");
        FrameTarget output{};
        output.width = w;
        output.height = h;
        output.color_format = color_format;
        output.depth_format = depth_format;
        const auto native_color=color_format==SurfaceColor::rgb565?DXGI_FORMAT_B5G6R5_UNORM:DXGI_FORMAT_R8G8B8A8_UNORM;
        // Only scene-sized surfaces are multisampled. Smaller render-to-texture
        // surfaces (the shadow masks) are data whose edges lie on guest pixel
        // centers; sample positions around a center would split their coverage.
        const bool scene=presentation || (targets.contains(0) && w==targets.at(0).width && h==targets.at(0).height);
        const auto count=shared?shared->image->samples:!scene?1U:color_format==SurfaceColor::rgb565?samples565:samples;
        D3D11_TEXTURE2D_DESC texture{};
        texture.Width=w*scale; texture.Height=h*scale; texture.MipLevels=texture.ArraySize=1;
        texture.Format=native_color; texture.SampleDesc.Count=count;
        texture.BindFlags=D3D11_BIND_RENDER_TARGET | (count==1?D3D11_BIND_SHADER_RESOURCE:0);
        if(shared) {
            if(shared->width!=w || shared->height!=h || shared->color_format!=color_format)
                throw std::runtime_error("Shared color image dimensions or format differ");
            output.image=shared->image;
        } else {
            auto image=std::make_shared<ColorImage>();
            image->format=native_color;image->samples=count;
            checked(device->CreateTexture2D(&texture,nullptr,&image->color), "Offscreen target");
            checked(device->CreateRenderTargetView(image->color.Get(),nullptr,&image->target), "Offscreen view");
            if(count>1) {
                auto resolved=texture;resolved.SampleDesc.Count=1;resolved.BindFlags=D3D11_BIND_SHADER_RESOURCE;
                checked(device->CreateTexture2D(&resolved,nullptr,&image->resolved),"Resolved target");
            } else image->resolved=image->color;
            checked(device->CreateShaderResourceView(image->resolved.Get(),nullptr,&image->view),"Target texture view");
            output.image=std::move(image);
        }
        texture.Format=depth_format==SurfaceDepth::z16?DXGI_FORMAT_D16_UNORM:DXGI_FORMAT_D24_UNORM_S8_UINT; texture.BindFlags=D3D11_BIND_DEPTH_STENCIL;
        checked(device->CreateTexture2D(&texture,nullptr,&output.depth), "Depth target");
        checked(device->CreateDepthStencilView(output.depth.Get(),nullptr,&output.depth_view), "Depth view");
        return output;
    }
    void unbind_textures() {
        if(std::exchange(geometry_bound,false)) context->GSSetShader(nullptr,nullptr,0);
        bound = {};
        std::array<ID3D11ShaderResourceView*,16> empty{};
        context->PSSetShaderResources(0,static_cast<UINT>(empty.size()),empty.data());
    }
    void select_target(std::uint32_t id) {
        const auto found=targets.find(id);
        if(found==targets.end()) throw std::runtime_error("Render target was not created");
        unbind_textures();context->OMSetRenderTargets(0,nullptr,nullptr);
        const auto& output=found->second;
        width=output.width;height=output.height;current_target=id;
        current_image=output.image.get();rtv=current_image->target;dsv=output.depth_view;
        auto color=rtv.Get();context->OMSetRenderTargets(1,&color,dsv.Get());
        const D3D11_VIEWPORT viewport{0,0,float(width*scale),float(height*scale),0,1};
        context->RSSetViewports(1,&viewport);
    }
    void resize(std::uint32_t w, std::uint32_t h) {
        extent(w,h);
        if (recording || current_target) throw std::runtime_error("Resize the main target outside frame submission");
        if (current_image && width==w && height==h) return;
        const auto required=std::size_t(w)*h*12;
        const auto prior=current_image?std::size_t(width)*height*12:0;
        if(required>256*1024*1024-(target_bytes-prior)) throw std::runtime_error("Render targets exceed 256 MiB");
        auto output=make_target(w,h,SurfaceColor::rgba8,SurfaceDepth::z24s8,nullptr,true);
        targets.insert_or_assign(0,std::move(output));target_bytes=target_bytes-prior+required;
        select_target(0);ended=false;
    }
};
Renderer::Renderer(std::uint32_t width, std::uint32_t height, bool warp, bool debug)
    : impl_(std::make_unique<Impl>(width, height, warp, debug)) {
    for(const auto& shader:static_vertex_shaders()) prepare_program(shader.program);
}
Renderer::~Renderer() {
    // Finish writing HUD enlargements copied for the disk cache.
    try { if (!impl_->hud_saves.empty()) impl_->write_hud_saves(true); } catch (...) {}
}
void Renderer::resize(std::uint32_t width, std::uint32_t height) { impl_->resize(width,height); }
std::uint32_t Renderer::create_target(std::uint32_t width,std::uint32_t height,SurfaceColor color,SurfaceDepth depth,std::uint32_t shared_color) {
    auto& r=*impl_;extent(width,height);
    if(r.recording) throw std::runtime_error("Create render targets before frame submission");
    const auto required=std::size_t(width)*height*12;
    if(!has_texture_slot() || required>256*1024*1024-r.target_bytes)
        throw std::runtime_error("Render target resource limit reached");
    const auto shared=r.targets.find(shared_color);
    if(shared_color!=UINT32_MAX && (!shared_color || shared==r.targets.end()))
        throw std::runtime_error("Share the color image of an existing auxiliary target");
    auto output=r.make_target(width,height,color,depth,shared==r.targets.end()?nullptr:&shared->second);
    const auto id=r.store_texture(output.image->view,1,output.image.get());
    r.targets.emplace(id,std::move(output));r.target_bytes+=required;
    if(color==SurfaceColor::rgb565) {
        RenderState conversion;conversion.texture_modes[0]=1;conversion.textures[0]=id;conversion.final_inputs={0x00000008,0x00001800};
        prepare(conversion);
    }
    return id;
}
void Renderer::set_target(std::uint32_t target) {impl_->select_target(target);}
void Renderer::grow_target(std::uint32_t target,std::uint32_t width,std::uint32_t height) {
    auto& r=*impl_;extent(width,height);
    const auto found=r.targets.find(target);
    if(!target || found==r.targets.end() || r.recording) throw std::runtime_error("Grow an existing auxiliary target outside submission");
    const auto original=found->second;
    if(width<original.width || height<original.height) throw std::runtime_error("Target growth cannot shrink either dimension");
    if(width==original.width && height==original.height) return;
    std::vector<std::uint32_t> aliases{target};
    for(const auto& [id,image]:r.targets) if(id!=target && image.image==original.image) aliases.push_back(id);
    const auto previous=std::size_t(original.width)*original.height*12*aliases.size();
    const auto required=std::size_t(width)*height*12*aliases.size();
    if(required>256*1024*1024-(r.target_bytes-previous)) throw std::runtime_error("Render targets exceed 256 MiB");
    r.unbind_textures();r.context->OMSetRenderTargets(0,nullptr,nullptr);
    for(const auto identifier:aliases) {
    const auto prior=r.targets.at(identifier);
    auto output=r.make_target(width,height,prior.color_format,prior.depth_format,
        identifier==target?nullptr:&r.targets.at(target));
    constexpr float black[4]{};
    if(identifier==target) {
        r.context->ClearRenderTargetView(output.image->target.Get(),black);
        r.copy_image(*output.image,*prior.image,0,0,0,0,prior.width*r.scale,prior.height*r.scale);
    }
    r.context->ClearDepthStencilView(output.depth_view.Get(),D3D11_CLEAR_DEPTH|(prior.depth_format==SurfaceDepth::z16?0:D3D11_CLEAR_STENCIL),1,0);
    // Depth/stencil resources require whole copies with matching dimensions.
    // Migrate their packed bits through ordinary typeless textures, then copy
    // the complete enlarged image back into its depth/stencil resource.
    // Multisampled depth has no partial copy and restarts cleared.
    if(output.image->samples==1 && prior.image->samples==1) {
    D3D11_TEXTURE2D_DESC packed{};packed.Width=prior.width*r.scale;packed.Height=prior.height*r.scale;
    packed.MipLevels=packed.ArraySize=1;packed.Format=prior.depth_format==SurfaceDepth::z16?DXGI_FORMAT_R16_TYPELESS:DXGI_FORMAT_R24G8_TYPELESS;packed.SampleDesc.Count=1;
    ComPtr<ID3D11Texture2D> previous_depth,grown_depth;
    checked(r.device->CreateTexture2D(&packed,nullptr,&previous_depth),"Previous depth transfer");
    packed.Width=width*r.scale;packed.Height=height*r.scale;
    checked(r.device->CreateTexture2D(&packed,nullptr,&grown_depth),"Grown depth transfer");
    r.context->CopyResource(previous_depth.Get(),prior.depth.Get());
    r.context->CopyResource(grown_depth.Get(),output.depth.Get());
    r.context->CopySubresourceRegion(grown_depth.Get(),0,0,0,0,previous_depth.Get(),0,nullptr);
    r.context->CopyResource(output.depth.Get(),grown_depth.Get());
    }
    auto& placed=r.targets.at(identifier);placed=std::move(output);
    r.textures[identifier]=placed.image->view;r.target_images[identifier]=placed.image.get();
    }
    r.target_bytes=r.target_bytes-previous+required;r.select_target(r.current_target);
}
void Renderer::copy_target(std::uint32_t destination) {
    auto& r=*impl_;
    const auto found=r.targets.find(destination);
    if(found==r.targets.end() || found->second.image.get()==r.current_image || found->second.width!=r.width || found->second.height!=r.height ||
        found->second.color_format!=r.targets.at(r.current_target).color_format)
        throw std::runtime_error("Target copy requires a distinct target with matching dimensions");
    r.unbind_textures();r.context->OMSetRenderTargets(0,nullptr,nullptr);
    r.context->CopyResource(found->second.image->color.Get(),r.current_image->color.Get());
    found->second.image->dirty=true;
    auto view=r.rtv.Get();r.context->OMSetRenderTargets(1,&view,r.dsv.Get());
}
void Renderer::copy_region(std::uint32_t destination,std::uint32_t source,
                          std::uint32_t sx,std::uint32_t sy,std::uint32_t dx,std::uint32_t dy,
                          std::uint32_t width,std::uint32_t height) {
    auto& r=*impl_;
    const auto from=r.targets.find(source),to=r.targets.find(destination);
    if(r.recording || from==r.targets.end() || to==r.targets.end())
        throw std::runtime_error("Copy color images between ended native targets");
    const auto& input=from->second;const auto& output=to->second;
    if(input.color_format!=output.color_format || sx>input.width || sy>input.height ||
       width>input.width-sx || height>input.height-sy || dx>output.width || dy>output.height ||
       width>output.width-dx || height>output.height-dy)
        throw std::runtime_error("Image copy rectangle or format differs from its surfaces");
    if(!width || !height || (input.image==output.image && sx==dx && sy==dy)) return;
    r.unbind_textures();r.context->OMSetRenderTargets(0,nullptr,nullptr);
    const auto s=r.scale;
    r.copy_image(*output.image,*input.image,sx*s,sy*s,dx*s,dy*s,width*s,height*s);
    auto view=r.rtv.Get();r.context->OMSetRenderTargets(1,&view,r.dsv.Get());
}
void Renderer::write_target(std::uint32_t target,std::uint32_t x,std::uint32_t y,
                            std::uint32_t width,std::uint32_t height,Bytes pixels,std::uint32_t pitch) {
    auto& r=*impl_;
    const auto found=r.targets.find(target);
    if(r.recording || !target || found==r.targets.end())
        throw std::runtime_error("Write guest pixels to an ended auxiliary target");
    const auto& output=found->second;
    const bool packed=output.color_format==SurfaceColor::rgb565;
    const std::size_t bytes=packed?2:4;
    if(x>output.width || y>output.height || width>output.width-x || height>output.height-y ||
       (width && height && (pitch<width*bytes || pixels.size()<std::size_t(height-1)*pitch+width*bytes)))
        throw std::runtime_error("Guest pixel rectangle exceeds its native image");
    if(!width || !height) return;
    // Each guest pixel covers a scale-by-scale block of host pixels.
    const auto s=r.scale,columns=width*s,rows=height*s;
    const auto row_bytes=columns*bytes;
    std::vector<std::byte> host(row_bytes*rows);
    for(std::uint32_t row=0;row<height;++row) {
        const auto* source=pixels.data()+std::size_t(row)*pitch;
        auto* line=host.data()+std::size_t(row)*s*row_bytes;
        for(std::uint32_t column=0;column<columns;++column) {
            const auto* texel=source+std::size_t(column/s)*bytes;
            auto* out=line+column*bytes;
            if(packed) {out[0]=texel[0];out[1]=texel[1];} // B5G6R5 has the R5G6B5 bit layout.
            else {out[0]=texel[2];out[1]=texel[1];out[2]=texel[0];out[3]=texel[3];}
        }
        for(unsigned copy=1;copy<s;++copy) std::memcpy(line+copy*row_bytes,line,row_bytes);
    }
    auto& image=*output.image;
    r.unbind_textures();r.context->OMSetRenderTargets(0,nullptr,nullptr);
    if(image.samples==1) {
        const D3D11_BOX region{x*s,y*s,0,x*s+columns,y*s+rows,1};
        r.context->UpdateSubresource(image.color.Get(),0,&region,host.data(),static_cast<UINT>(row_bytes),0);
    } else {
        // Multisampled images cannot be updated directly. Load each pixel through the copy shader.
        D3D11_TEXTURE2D_DESC upload{};
        upload.Width=columns;upload.Height=rows;upload.MipLevels=upload.ArraySize=1;upload.Format=image.format;
        upload.SampleDesc.Count=1;upload.Usage=D3D11_USAGE_IMMUTABLE;upload.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        const D3D11_SUBRESOURCE_DATA initial{host.data(),static_cast<UINT>(row_bytes),0};
        ComPtr<ID3D11Texture2D> texture;ComPtr<ID3D11ShaderResourceView> view;
        checked(r.device->CreateTexture2D(&upload,&initial,&texture),"Guest pixel upload");
        checked(r.device->CreateShaderResourceView(texture.Get(),nullptr,&view),"Guest pixel view");
        D3D11_TEXTURE2D_DESC whole{};image.color->GetDesc(&whole);
        r.blit(image.target.Get(),view.Get(),{0,0,float(whole.Width),float(whole.Height),0,1},
            {LONG(x*s),LONG(y*s),LONG(x*s+columns),LONG(y*s+rows)},
            {-std::int32_t(x*s),-std::int32_t(y*s),1,0});
    }
    image.dirty=true;
    auto view=r.rtv.Get();r.context->OMSetRenderTargets(1,&view,r.dsv.Get());
}
void Renderer::copy_to_main() {
    auto& r=*impl_;
    if(r.recording || !r.current_target) throw std::runtime_error("Copy an ended auxiliary target to the main image");
    const auto source=r.current_image;
    const auto identifier=r.current_target;
    const auto format=r.targets.at(identifier).color_format;
    const auto width=r.width,height=r.height;
    const auto& main=r.targets.at(0);
    if(main.width!=width || main.height!=height) throw std::runtime_error("Presentation target dimensions differ");
    r.select_target(0);
    if(format==SurfaceColor::rgb565) {
        RenderState state;state.texture_modes[0]=1;state.textures[0]=identifier;state.final_inputs={0x00000008,0x00001800};
        prepare(state);begin(0,1,false);
        std::array<Vertex,4> vertices{};
        constexpr std::array<Float4,4> positions{{{-1,1,0,1},{1,1,0,1},{1,-1,0,1},{-1,-1,0,1}}};
        for(unsigned i=0;i<4;++i) {vertices[i].position=positions[i];vertices[i].uv[0]={(i==1 || i==2)?1.0f:0.0f,i>=2?1.0f:0.0f,0,1};}
        constexpr std::array<std::uint32_t,6> indices{0,1,2,0,2,3};draw(state,vertices,indices);end();return;
    }
    r.unbind_textures();r.context->OMSetRenderTargets(0,nullptr,nullptr);
    r.context->CopyResource(r.current_image->color.Get(),source->color.Get());
    r.current_image->dirty=true;
    r.ended=true;
}
ID3D11Device* Renderer::native_device() const {return impl_->device.Get();}
ID3D11DeviceContext* Renderer::native_context() const {return impl_->context.Get();}
ID3D11ShaderResourceView* Renderer::window_icon() {
    auto& r = *impl_;
    if (r.window_icon) return r.window_icon.Get();
    D3D11_TEXTURE2D_DESC desc{};
    std::vector<std::uint8_t> pixels;
#ifdef _WIN32
    const auto icon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    if (!icon) throw std::runtime_error("Cannot load the application icon");
    ComScope scope;
    ComPtr<IWICBitmap> bitmap;
    checked(image_factory()->CreateBitmapFromHICON(icon, &bitmap), "Application icon bitmap");
    ComPtr<IWICBitmapSource> rgba;
    checked(WICConvertBitmapSource(GUID_WICPixelFormat32bppRGBA, bitmap.Get(), &rgba), "Application icon conversion");
    checked(rgba->GetSize(&desc.Width, &desc.Height), "Application icon dimensions");
    extent(desc.Width, desc.Height);
    pixels.resize(desc.Width * desc.Height * 4);
    checked(rgba->CopyPixels(nullptr, desc.Width * 4, static_cast<UINT>(pixels.size()), pixels.data()), "Application icon pixels");
#else
    const auto png = application_icon();
    auto* loaded = SDL_LoadPNG_IO(SDL_IOFromConstMem(png.data(), png.size()), true);
    if (!loaded) throw std::runtime_error(std::format("Cannot load the application icon: {}", SDL_GetError()));
    auto* converted = SDL_ConvertSurface(loaded, SDL_PIXELFORMAT_RGBA32);
    SDL_DestroySurface(loaded);
    if (!converted) throw std::runtime_error(std::format("Cannot convert the application icon: {}", SDL_GetError()));
    desc.Width = UINT(converted->w);
    desc.Height = UINT(converted->h);
    pixels.resize(std::size_t(desc.Width) * desc.Height * 4);
    for (UINT y = 0; y < desc.Height; ++y)
        std::memcpy(pixels.data() + std::size_t(y) * desc.Width * 4, static_cast<const std::uint8_t*>(converted->pixels) + std::size_t(y) * converted->pitch, desc.Width * 4);
    SDL_DestroySurface(converted);
    extent(desc.Width, desc.Height);
#endif
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA data{pixels.data(), desc.Width * 4, 0};
    ComPtr<ID3D11Texture2D> texture;
    checked(r.device->CreateTexture2D(&desc, &data, &texture), "Application icon texture");
    checked(r.device->CreateShaderResourceView(texture.Get(), nullptr, &r.window_icon), "Application icon view");
    return r.window_icon.Get();
}
void Renderer::attach_window(void* native_window) {
    auto& r=*impl_;
#ifdef _WIN32
    if(r.window || !native_window || !IsWindow(static_cast<HWND>(native_window)))
        throw std::runtime_error("Attach one valid native window to the renderer");
    const auto window=static_cast<HWND>(native_window);
#else
    // DXVK Native takes the SDL window itself where Windows takes its HWND.
    const auto window=static_cast<SDL_Window*>(native_window);
    if(r.window || !window || !SDL_GetWindowID(window))
        throw std::runtime_error("Attach one valid native window to the renderer");
#endif
    ComPtr<IDXGIDevice> device;ComPtr<IDXGIAdapter> adapter;ComPtr<IDXGIFactory2> factory;
    checked(r.device.As(&device),"Presentation device");checked(device->GetAdapter(&adapter),"Presentation adapter");
    checked(adapter->GetParent(IID_PPV_ARGS(&factory)),"Presentation factory");
    ComPtr<IDXGIFactory5> factory5;
    BOOL tearing = FALSE;
    if (SUCCEEDED(factory.As(&factory5)) &&
        SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,&tearing,sizeof(tearing))) && tearing)
        r.swapchain_flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    DXGI_SWAP_CHAIN_DESC1 description{};
    description.Width=r.width;description.Height=r.height;description.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count=1;description.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.BufferCount=2;description.SwapEffect=DXGI_SWAP_EFFECT_FLIP_DISCARD;description.Scaling=DXGI_SCALING_STRETCH;
    description.Flags=r.swapchain_flags;
#ifdef _WIN32
    checked(factory->CreateSwapChainForHwnd(r.device.Get(),window,&description,nullptr,nullptr,&r.swapchain),"Window swapchain");
    checked(factory->MakeWindowAssociation(window,DXGI_MWA_NO_ALT_ENTER),"Window association");
#else
    checked(factory->CreateSwapChainForHwnd(r.device.Get(),reinterpret_cast<HWND>(window),&description,nullptr,nullptr,&r.swapchain),"Window swapchain");
#endif
    const auto ps=r.shader(ShaderKind::display_pixel);
    checked(r.device->CreatePixelShader(ps.data(),ps.size(),nullptr,&r.display_ps),"Display pixel shader");
    const auto movie=r.shader(ShaderKind::movie_display);
    checked(r.device->CreatePixelShader(movie.data(),movie.size(),nullptr,&r.movie_display_ps),"Movie display shader");
    D3D11_RASTERIZER_DESC raster{};raster.FillMode=D3D11_FILL_SOLID;raster.CullMode=D3D11_CULL_NONE;raster.DepthClipEnable=true;
    checked(r.device->CreateRasterizerState(&raster,&r.display_raster),"Display rasterizer");
    D3D11_DEPTH_STENCIL_DESC depth{};
    depth.DepthFunc=D3D11_COMPARISON_ALWAYS;
    depth.FrontFace=depth.BackFace={D3D11_STENCIL_OP_KEEP,D3D11_STENCIL_OP_KEEP,D3D11_STENCIL_OP_KEEP,D3D11_COMPARISON_ALWAYS};
    checked(r.device->CreateDepthStencilState(&depth,&r.display_depth),"Display depth state");
    D3D11_TEXTURE1D_DESC ramp{};
    ramp.Width=256; ramp.MipLevels=1; ramp.ArraySize=1; ramp.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    ramp.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    checked(r.device->CreateTexture1D(&ramp,nullptr,&r.display_gamma),"Gamma lookup texture");
    checked(r.device->CreateShaderResourceView(r.display_gamma.Get(),nullptr,&r.display_gamma_view),"Gamma lookup view");
    std::array<std::array<std::byte, 3>, 256> identity;
    for (unsigned i=0;i<identity.size();++i) identity[i].fill(static_cast<std::byte>(i));
    display_gamma(identity);
    const auto video=r.shader(ShaderKind::video_overlay);
    checked(r.device->CreatePixelShader(video.data(),video.size(),nullptr,&r.video_ps),"Video overlay shader");
    const auto deblock=r.shader(ShaderKind::movie_deblock);
    checked(r.device->CreatePixelShader(deblock.data(),deblock.size(),nullptr,&r.movie_deblock_ps),"Movie deblocking shader");
    D3D11_BUFFER_DESC overlay{};
    static_assert(sizeof(VideoOverlay::Geometry)==48);
    overlay.ByteWidth=sizeof(VideoOverlay::Geometry);
    overlay.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    checked(r.device->CreateBuffer(&overlay,nullptr,&r.video_constants),"Video overlay constants");
    r.window=window;
}
void Renderer::display_gamma(std::span<const std::array<std::byte, 3>, 256> gamma) {
    auto& r = *impl_;
    std::array<std::array<std::byte, 4>, 256> data;
    for (unsigned i=0;i<data.size();++i) data[i]={gamma[i][0],gamma[i][1],gamma[i][2],std::byte{255}};
    r.context->UpdateSubresource(r.display_gamma.Get(),0,nullptr,data.data(),0,0);
}
bool Renderer::display(const VideoOverlay* video, float shape) {
    auto& r=*impl_;
    if(!r.window || !r.ended || r.recording) throw std::runtime_error("Display the completed main target on its attached window");
#ifdef _WIN32
    RECT rectangle{};if(!GetClientRect(r.window,&rectangle)) throw std::runtime_error("Cannot read window dimensions");
    const auto width=static_cast<std::uint32_t>(rectangle.right),height=static_cast<std::uint32_t>(rectangle.bottom);
#else
    int pixel_width=0,pixel_height=0;
    if(!SDL_GetWindowSizeInPixels(r.window,&pixel_width,&pixel_height)) throw std::runtime_error(SDL_GetError());
    const auto width=static_cast<std::uint32_t>(pixel_width),height=static_cast<std::uint32_t>(pixel_height);
#endif
    if(!width || !height) return false;
    extent(width,height,D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION);
    r.apply_enhancements();
    const auto& main = r.targets.at(0);
    r.unbind_textures();r.context->OMSetRenderTargets(0,nullptr,nullptr);
    // Movies compose over the guest-resolution image exactly as at 1x. The
    // game image is anti-aliased at its internal resolution.
    ID3D11ShaderResourceView* texture=nullptr;
    if(video) texture=r.native_image(main).second;
    else {
        r.resolve(*main.image);
        texture=main.image->view.Get();
        if(r.fxaa) {
            const auto w=main.width*r.scale,h=main.height*r.scale;
            r.fxaa_image.resize(r.device.Get(),w,h,main.image->format,true);
            r.blit(r.fxaa_image.target.Get(),texture,{0,0,float(w),float(h),0,1},{0,0,LONG(w),LONG(h)},{},r.fxaa_ps.Get());
            texture=r.fxaa_image.view.Get();
        }
    }
    if(!r.window_view || r.window_width!=width || r.window_height!=height) {
        r.window_view.Reset();checked(r.swapchain->ResizeBuffers(0,width,height,DXGI_FORMAT_UNKNOWN,r.swapchain_flags),"Window resize");
        ComPtr<ID3D11Texture2D> buffer;checked(r.swapchain->GetBuffer(0,IID_PPV_ARGS(&buffer)),"Window buffer");
        checked(r.device->CreateRenderTargetView(buffer.Get(),nullptr,&r.window_view),"Window render target");
        r.window_width=width;r.window_height=height;
    }
    auto output=r.window_view.Get();
    const float aspect = shape > 0 ? shape : float(main.width) / main.height;
    const float image_height = std::min(float(height), width / aspect), image_width = image_height * aspect;
    const D3D11_VIEWPORT viewport{(width-image_width)/2,(height-image_height)/2,image_width,image_height,0,1};
    r.context->RSSetState(r.display_raster.Get());r.context->OMSetDepthStencilState(r.display_depth.Get(),0);
    r.context->OMSetBlendState(nullptr,nullptr,UINT_MAX);
    r.context->IASetInputLayout(nullptr);r.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    r.context->VSSetShader(r.display_vs.Get(),nullptr,0);r.context->PSSetShader(r.display_ps.Get(),nullptr,0);
    auto sampler=r.display_sampler.Get();
    float movie_scale=1.f;
    if (video) {
        const auto& geo=video->geometry;
        const auto pairs=(geo.width+1)/2;
        if (!geo.height || !pairs || video->pitch < pairs*4 ||
            video->pairs.size() < std::uint64_t(video->pitch)*(geo.height-1)+pairs*4)
            throw std::runtime_error("Video overlay storage is too small");
        r.video_pairs.resize(r.device.Get(),pairs,geo.height,DXGI_FORMAT_R8G8B8A8_UINT,false);
        r.video_composite.resize(r.device.Get(),main.width,main.height,DXGI_FORMAT_R8G8B8A8_UNORM,true,true);
        r.context->UpdateSubresource(r.video_constants.Get(),0,nullptr,&geo,0,0);
        auto target=r.video_composite.target.Get();
        auto constants=r.video_constants.Get();
        const std::array inputs{texture,r.video_pairs.view.Get()};
        const D3D11_VIEWPORT native{0,0,float(main.width),float(main.height),0,1};
        r.context->OMSetRenderTargets(1,&target,nullptr);
        r.context->RSSetViewports(1,&native);
        // The XMV player programs a 639x479 overlay on the 640x480 scanout.
        const bool full_frame=!geo.keyed && geo.width==geo.dest_width && geo.height==geo.dest_height &&
            geo.dest_width>=main.width-1 && geo.dest_width<=main.width &&
            geo.dest_height>=main.height-1 && geo.dest_height<=main.height &&
            geo.left==0 && geo.top==0 && geo.start_x==0 && geo.start_y==0 &&
            geo.step_x==(1u<<20) && geo.step_y==(1u<<20);
        const auto matte=full_frame && video->matte_rows<main.height/2 ? video->matte_rows : 0;
        movie_scale=std::min(image_width/main.width,image_height/(main.height-2*matte));
        const bool enlarged=full_frame && movie_scale>1.001f;
        if(!enlarged) r.movie_filter.reset();
        const auto pixels=enlarged ? r.movie_filter.frame(*video) : video->pairs;
        r.context->UpdateSubresource(r.video_pairs.texture.Get(),0,nullptr,pixels.data(),video->pitch,0);
        r.context->PSSetShader(enlarged ? r.movie_deblock_ps.Get() : r.video_ps.Get(),nullptr,0);
        r.context->PSSetConstantBuffers(0,1,&constants);
        r.context->PSSetShaderResources(0,2,inputs.data());
        r.context->Draw(3,0);
        texture=r.video_composite.view.Get();
    }
    r.context->OMSetRenderTargets(1,&output,nullptr);
    const float black[4]={0,0,0,1};r.context->ClearRenderTargetView(output,black);
    r.context->RSSetViewports(1,&viewport);
    if (video) {
        const std::array framing{image_width/(main.width*movie_scale),image_height/(main.height*movie_scale),
                                 float(main.width),float(main.height)};
        if (framing[0]>1.00001f || framing[1]>1.00001f || movie_scale<1.f)
            r.context->GenerateMips(texture);
        auto constants=r.blit_constants.Get();
        r.context->UpdateSubresource(constants,0,nullptr,framing.data(),0,0);
        r.context->PSSetConstantBuffers(0,1,&constants);
        r.context->PSSetShader(r.movie_display_ps.Get(),nullptr,0);
    } else {
        r.movie_filter.reset();
        r.context->PSSetShader(r.display_ps.Get(),nullptr,0);
    }
    const std::array textures{texture,r.display_gamma_view.Get()};
    r.context->PSSetShaderResources(0,static_cast<UINT>(textures.size()),textures.data());
    r.context->PSSetSamplers(0,1,&sampler);r.context->Draw(3,0);
    r.unbind_textures();r.displaying=true;return true;
}
void Renderer::present(bool vsync) {
    auto& r=*impl_;
    if(!r.displaying) throw std::runtime_error("Display a frame before presenting");
    const UINT flags = !vsync && (r.swapchain_flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) ? DXGI_PRESENT_ALLOW_TEARING : 0;
    checked(r.swapchain->Present(vsync?1:0,flags),"Window presentation");r.displaying=false;
    // Enlarge queued HUD artwork after the frame, for 12% of the measured
    // presentation interval (0.25 to 2 ms of GPU time).
    const auto now=std::chrono::steady_clock::now();
    if(r.presented++) {
        const auto interval=std::chrono::duration<double,std::milli>(now-r.last_present).count();
        r.present_interval_ms=0.9*r.present_interval_ms+0.1*std::min(interval,250.0);
    }
    r.last_present=now;
    if(r.upscaler && r.upscaler->queued()) r.finish_enlargements(std::clamp(0.12*r.present_interval_ms,0.25,2.0));
    if(!r.hud_saves.empty()) r.write_hud_saves(false);
}
void Renderer::Impl::finish_enlargements(double target_ms) {
    for(auto& [content,result]:upscaler->step(false,target_ms)) {
        ++(result.network?stats.hud_network:stats.hud_filtered);
        save_enlargement(content,result);
        add_enlargement(content,std::move(result.view),result.bytes,true);
    }
}
void Renderer::Impl::add_enlargement(std::uint64_t content,ComPtr<ID3D11ShaderResourceView> view,std::size_t bytes,bool refine) {
    if(const auto found=enlargements.find(content);found!=enlargements.end()) enlarged_bytes-=found->second.bytes;
    enlarged_bytes+=bytes;
    const auto entry=enlargements.insert_or_assign(content,Enlargement{std::move(view),bytes,presented,refine?last_present:std::chrono::steady_clock::time_point{}}).first;
    for(auto& texture:hud_textures) if(texture.content==content) texture.art=&entry->second;
    // Keep enlargements within their budget, least recently drawn first.
    while(enlarged_bytes>enlarged_capacity && enlargements.size()>1) {
        const auto oldest=std::ranges::min_element(enlargements,{},[](const auto& item){return item.second.used;});
        for(auto& texture:hud_textures) if(texture.art==&oldest->second) texture={};
        enlarged_bytes-=oldest->second.bytes;
        enlargements.erase(oldest);
    }
}
std::filesystem::path Renderer::Impl::hud_disk_path(std::uint64_t content) const {
    return hud_disk/std::format("{:016X}-{}-v2.hud",content,hud_factor);
}
Renderer::Impl::HudDiskHeader Renderer::Impl::hud_disk_header(unsigned w,unsigned h,bool network) const {
    HudDiskHeader header{{'S','C','M','M','H','U','D','1'},2,hud_factor,w,h,network,{}};
    for(unsigned i=0;i<32;++i)
        header.model[i]=static_cast<std::uint8_t>(std::stoul(std::string(upscaler_model_sha256.substr(i*2,2)),nullptr,16));
    return header;
}
bool Renderer::Impl::load_enlargement(std::uint64_t content,unsigned width,unsigned height) {
    if(hud_disk.empty()) return false;
    const auto w=width*hud_factor,h=height*hud_factor;
    const auto path=hud_disk_path(content);
    std::ifstream file(path,std::ios::binary);
    if(!file) return false;
    HudDiskHeader header{},expected=hud_disk_header(w,h,false);
    if(!file.read(reinterpret_cast<char*>(&header),sizeof(header))) return false;
    if(header.network>1) return false;
    expected.network=header.network;
    if(std::memcmp(&header,&expected,sizeof(header))) return false;
    std::vector<std::byte> pixels(std::size_t(w)*h*4);
    if(!file.read(reinterpret_cast<char*>(pixels.data()),static_cast<std::streamsize>(pixels.size())) ||
       file.peek()!=std::char_traits<char>::eof() || file.bad()) return false;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width=w;desc.Height=h;desc.MipLevels=0;desc.ArraySize=1;
    desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;desc.SampleDesc.Count=1;
    desc.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET;desc.MiscFlags=D3D11_RESOURCE_MISC_GENERATE_MIPS;
    ComPtr<ID3D11Texture2D> texture;ComPtr<ID3D11ShaderResourceView> view;
    if(FAILED(device->CreateTexture2D(&desc,nullptr,&texture)) || FAILED(device->CreateShaderResourceView(texture.Get(),nullptr,&view)))
        return false;
    context->UpdateSubresource(texture.Get(),0,nullptr,pixels.data(),w*4,0);
    context->GenerateMips(view.Get());
    std::size_t bytes=0;
    for(unsigned mw=w,mh=h;;mw=std::max(1U,mw/2),mh=std::max(1U,mh/2)) {bytes+=std::size_t(mw)*mh*4;if(mw==1 && mh==1) break;}
    add_enlargement(content,std::move(view),bytes);
    ++stats.hud_disk_loads;
    // Pruning removes the least recently written files; a load counts as a use.
    std::error_code error;
    std::filesystem::last_write_time(path,std::filesystem::file_time_type::clock::now(),error);
    return true;
}
void Renderer::Impl::save_enlargement(std::uint64_t content,const InterfaceUpscaler::Result& result) {
    if(hud_disk.empty() || hud_saves.size()>=32) return;
    const auto path=hud_disk_path(content);
    // A rejected or stale disk entry must be replaceable after recomputation.
    if(std::ranges::find(hud_saves,path,&HudSave::path)!=hud_saves.end()) return;
    ComPtr<ID3D11Resource> resource;result.view->GetResource(&resource);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width=result.width;desc.Height=result.height;desc.MipLevels=desc.ArraySize=1;
    desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;desc.SampleDesc.Count=1;
    desc.Usage=D3D11_USAGE_STAGING;desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    HudSave save{nullptr,path,hud_disk_header(result.width,result.height,result.network)};
    if(FAILED(device->CreateTexture2D(&desc,nullptr,&save.staging))) return;
    context->CopySubresourceRegion(save.staging.Get(),0,0,0,0,resource.Get(),0,nullptr);
    hud_saves.push_back(std::move(save));
}
void Renderer::Impl::write_hud_saves(bool wait) {
    for(auto save=hud_saves.begin();save!=hud_saves.end();) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if(context->Map(save->staging.Get(),0,D3D11_MAP_READ,wait?0:D3D11_MAP_FLAG_DO_NOT_WAIT,&mapped)!=S_OK) {++save;continue;}
        const auto& header=save->header;
        auto temporary=save->path;temporary+=".tmp";
        std::error_code error;
        std::filesystem::create_directories(hud_disk,error);
        bool created=false,written=false;
        if(!error) {
            std::ofstream file(temporary,std::ios::binary|std::ios::noreplace);
            if(file) {
                created=true;
                file.write(reinterpret_cast<const char*>(&header),sizeof(header));
                for(unsigned y=0;y<header.height;++y)
                    file.write(static_cast<const char*>(mapped.pData)+std::size_t(y)*mapped.RowPitch,static_cast<std::streamsize>(header.width)*4);
                file.close();
                written=static_cast<bool>(file);
            }
        }
        context->Unmap(save->staging.Get(),0);
        if(written) {
            const auto previous=std::filesystem::file_size(save->path,error);
            std::filesystem::rename(temporary,save->path,error);
            if(!error && previous!=std::uintmax_t(-1)) hud_disk_bytes-=std::min(previous,hud_disk_bytes);
        }
        if(written && !error) {
            hud_disk_bytes+=sizeof(header)+std::uintmax_t(header.width)*header.height*4;
            ++stats.hud_disk_saves;
            if(hud_disk_bytes>hud_disk_limit) prune_hud_disk(hud_disk_limit*3/4);
        } else if(created) std::filesystem::remove(temporary,error);
        save=hud_saves.erase(save);
    }
}
// Removes the least recently written cache files until the rest fit target.
void Renderer::Impl::prune_hud_disk(std::uintmax_t target) {
    std::vector<std::pair<std::filesystem::file_time_type,std::filesystem::path>> files;
    std::error_code error;
    hud_disk_bytes=0;
    for(std::filesystem::directory_iterator it(hud_disk,error),end;it!=end;it.increment(error)) {
        if(!std::filesystem::is_regular_file(it->symlink_status(error))) continue;
        if(it->path().extension()==".tmp" && hud_cache_file(it->path().stem())) {
            // An interrupted save would block its artwork forever. Another
            // running copy finishes and renames its file within moments.
            const auto time=it->last_write_time(error);
            if(!error && std::filesystem::file_time_type::clock::now()-time>std::chrono::minutes(1))
                std::filesystem::remove(it->path(),error);
            continue;
        }
        if(!hud_cache_file(it->path())) continue;
        const auto size=it->file_size(error);
        if(error) continue;
        const auto time=it->last_write_time(error);
        if(error) continue;
        hud_disk_bytes+=size;
        files.emplace_back(time,it->path());
    }
    std::ranges::sort(files);
    for(const auto& [time,path]:files) {
        if(hud_disk_bytes<=target) break;
        const auto size=std::filesystem::file_size(path,error);
        if(!error && std::filesystem::remove(path,error)) hud_disk_bytes-=std::min(size,hud_disk_bytes);
    }
}
void Renderer::hud_cache(const std::filesystem::path& directory) {
    auto& r=*impl_;
    r.hud_saves.clear();r.hud_disk=directory;r.hud_disk_bytes=0;
    std::error_code error;
    if(!directory.empty() && std::filesystem::is_directory(directory,error)) r.prune_hud_disk(Impl::hud_disk_limit);
}
void Renderer::Impl::configure_hud() {
    // The enlargement factor follows the internal resolution, up to the
    // network's x4. Changing it or turning the option off restores every original.
    const UINT factor=requested.upscaled_hud && scale>=2?std::min<UINT>(scale,4):0;
    if(factor==hud_factor) return;
    if(upscaler) upscaler->clear();
    enlargements.clear();enlarged_bytes=0;
    std::ranges::fill(hud_textures,HudTexture{});
    unbind_textures();
    hud_factor=0;
    if(!factor) return;
    try {
        if(!hud_preview) {
            const auto code=shader(ShaderKind::hud_preview);
            checked(device->CreatePixelShader(code.data(),code.size(),nullptr,&hud_preview),"HUD preview shader");
        }
        if(!upscaler) upscaler=std::make_unique<InterfaceUpscaler>(device.Get(),context.Get());
        hud_factor=factor;
    } catch(const std::exception& error) {
        enhancement_error=std::string("Upscaled HUD is unavailable: ")+error.what();
    }
}
void Renderer::interface_texture(std::uint32_t id,std::uint64_t content) {
    auto& r=*impl_;
    // Only uploaded 2D images up to 1024 texels a side; rendered surfaces and
    // cube or volume textures keep their originals.
    if(!r.hud_factor || !content || id>=r.textures.size() || !r.textures[id] || r.texture_dimensions[id]!=1 || r.target_images[id]) return;
    const auto [width,height]=r.texture_sizes[id];
    if(!width || !height || std::max(width,height)>1024) return;
    auto& texture=r.hud_textures[id];
    if(texture.content==content) return;
    texture={content,nullptr};
    if(const auto found=r.enlargements.find(content); found!=r.enlargements.end()) {
        texture.art=&found->second;
        return;
    }
    if(r.upscaler->queued(content) || r.load_enlargement(content,width,height)) return;
    r.upscaler->request(content,r.textures[id],width,height,r.hud_factor);
    ++r.stats.hud_requests;
}

static std::size_t resident_size(const TextureData& texture) {
    return texture.bytes.size() * (texture.format == TextureFormat::indexed8 ? 4U : texture.format == TextureFormat::a8l8 ? 2U : 1U);
}
bool Renderer::can_upload(const TextureData& texture) const {
    const auto& r = *impl_;
    return has_texture_slot() && resident_size(texture) <= 256*1024*1024 - r.texture_bytes;
}
bool Renderer::has_texture_slot() const {
    return !impl_->free_textures.empty() || impl_->textures.size() < 4096;
}
void Renderer::release_texture(std::uint32_t id) {
    auto& r = *impl_;
    r.texture_bytes -= r.uploaded_bytes.at(id);
    r.uploaded_bytes.erase(id);
    r.textures[id].Reset();
    const auto content=r.hud_textures[id].content;
    r.hud_textures[id] = {};
    if(content && r.upscaler && r.upscaler->queued(content) &&
       std::ranges::find(r.hud_textures,content,&Impl::HudTexture::content)==r.hud_textures.end())
        r.upscaler->cancel(content);
    r.free_textures.push_back(id);
}
std::uint32_t Renderer::upload(const TextureData& texture) {
    auto& r = *impl_;
    if (r.recording) throw std::runtime_error("Upload textures before frame submission");
    extent(texture.width, texture.height);
    if (!texture.depth || texture.depth>2048 || (texture.depth>1 && (texture.width>2048 || texture.height>2048)) ||
        texture.bytes.size() > 64 * 1024 * 1024 || !texture.mip_levels ||
        texture.mip_levels > static_cast<unsigned>(std::bit_width(std::max({texture.width, texture.height,texture.depth}))))
        throw std::runtime_error("Invalid texture size or mip count");
    DXGI_FORMAT format;
    unsigned bpp = 0, block = 0;
    bool swizzled = false;
    const bool expand_luminance=texture.format==TextureFormat::a8l8;
    const bool indexed = texture.format == TextureFormat::indexed8;
    switch (texture.format) {
    case TextureFormat::a8l8: format = DXGI_FORMAT_B8G8R8A8_UNORM; bpp = 2; swizzled = true; break;
    case TextureFormat::argb4: format = DXGI_FORMAT_B4G4R4A4_UNORM; bpp = 2; swizzled = true; break;
    case TextureFormat::rgb565: format = DXGI_FORMAT_B5G6R5_UNORM; bpp = 2; swizzled = true; break;
    case TextureFormat::argb8: format = DXGI_FORMAT_B8G8R8A8_UNORM; bpp = 4; swizzled = true; break;
    case TextureFormat::xrgb8: format = DXGI_FORMAT_B8G8R8X8_UNORM; bpp = 4; swizzled = true; break;
    case TextureFormat::indexed8: format = DXGI_FORMAT_B8G8R8A8_UNORM; bpp = 1; swizzled = true; break;
    case TextureFormat::argb8_linear: format = DXGI_FORMAT_B8G8R8A8_UNORM; bpp = 4; break;
    case TextureFormat::xrgb8_linear: format = DXGI_FORMAT_B8G8R8X8_UNORM; bpp = 4; break;
    case TextureFormat::dxt1: format = DXGI_FORMAT_BC1_UNORM; block = 8; break;
    case TextureFormat::dxt3: format = DXGI_FORMAT_BC2_UNORM; block = 16; break;
    case TextureFormat::dxt5: format = DXGI_FORMAT_BC3_UNORM; block = 16; break;
    default: throw std::runtime_error("Unsupported NV097 texture format: " + hex32(static_cast<std::uint32_t>(texture.format)));
    }
    if (swizzled && (!std::has_single_bit(texture.width) || !std::has_single_bit(texture.height) || !std::has_single_bit(texture.depth)))
        throw std::runtime_error("Swizzled texture dimensions must be powers of two");
    if (block && ((texture.width % 4) || (texture.height % 4)))
        throw std::runtime_error("BC top-level dimensions must be multiples of four");
    if (texture.pitch && (swizzled || block || texture.mip_levels != 1))
        throw std::runtime_error("An explicit pitch requires a single linear mip");
    if (indexed && (texture.palette.size() < 128 || texture.palette.size() > 1024 || !std::has_single_bit(texture.palette.size())))
        throw std::runtime_error("Invalid palette size for NV097 indexed texture");
    if (!can_upload(texture)) throw std::runtime_error("Texture resource limit reached");
    if(texture.cubemap && (texture.width!=texture.height || texture.depth!=1)) throw std::runtime_error("Cubemap faces must be square and two-dimensional");
    const auto faces=texture.cubemap?6U:1U;
    std::vector<D3D11_SUBRESOURCE_DATA> data(texture.mip_levels*faces);
    std::vector<std::vector<std::byte>> linear(texture.mip_levels*faces);
    std::size_t offset = 0;
    for(unsigned face=0;face<faces;++face) for (unsigned mip = 0; mip < texture.mip_levels; ++mip) {
        const auto subresource=face*texture.mip_levels+mip;
        if (face && !mip) offset = (offset + 127) & ~std::size_t(127);
        const auto w = std::max(1U, texture.width >> mip), h = std::max(1U, texture.height >> mip), d=std::max(1U,texture.depth>>mip);
        const auto pitch = texture.pitch ? texture.pitch : block ? ((w + 3) / 4) * block : w * bpp;
        if (pitch < w * bpp) throw std::runtime_error("Texture pitch is shorter than a row");
        const auto slice = std::size_t(pitch) * (block ? (h + 3) / 4 : h),size=slice*d;
        if (offset > texture.bytes.size() || size > texture.bytes.size() - offset) throw std::runtime_error("Truncated texture mip payload");
        const auto input_bytes = texture.bytes.subspan(offset, size);
        const void* pixels = input_bytes.data();
        if (swizzled) {
            const auto output_bpp=(expand_luminance || indexed)?4U:bpp;
            auto& output = linear[subresource]; output.resize(std::size_t(w)*h*d*output_bpp);
            std::uint32_t mx = 0, my = 0, mz=0,bit = 1;
            for (unsigned dimension = 1; dimension < std::max({w,h,d}); dimension <<= 1) {
                if (dimension < w) { mx |= bit; bit <<= 1; }
                if (dimension < h) { my |= bit; bit <<= 1; }
                if (dimension < d) { mz |= bit; bit <<= 1; }
            }
            std::uint32_t sz=0;
            for(unsigned z=0;z<d;++z) {
                std::uint32_t sy = 0;
                for (unsigned y = 0; y < h; ++y) {
                    std::uint32_t sx = 0;
                    for (unsigned x = 0; x < w; ++x) {
                        auto* destination=output.data()+((std::size_t(z)*h+y)*w+x)*output_bpp;
                        const auto* source=input_bytes.data()+(sx+sy+sz)*bpp;
                        if(expand_luminance) {
                            destination[0]=destination[1]=destination[2]=source[0];destination[3]=source[1];
                        } else if (indexed) {
                            const auto palette_offset = std::to_integer<unsigned>(*source) * 4;
                            if (palette_offset >= texture.palette.size()) throw std::runtime_error("NV097 texture index exceeds its palette");
                            std::memcpy(destination, texture.palette.data() + palette_offset, 4);
                        } else std::memcpy(destination,source,bpp);
                        sx = (sx - mx) & mx;
                    }
                    sy = (sy - my) & my;
                }
                sz=(sz-mz)&mz;
            }
            pixels = output.data();
        }
        const auto upload_pitch=(expand_luminance || indexed)?w*4:static_cast<unsigned>(pitch);
        const auto upload_slice=(expand_luminance || indexed)?std::size_t(upload_pitch)*h:slice;
        data[subresource] = {pixels, upload_pitch, static_cast<UINT>(upload_slice)};
        offset += size;
    }
    if (offset != texture.bytes.size()) throw std::runtime_error("Texture payload has trailing bytes; specify its full mip count");
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = texture.width; desc.Height = texture.height; desc.MipLevels = texture.mip_levels;
    desc.ArraySize = faces; desc.Format = format; desc.SampleDesc.Count = 1;
    desc.MiscFlags=texture.cubemap?D3D11_RESOURCE_MISC_TEXTURECUBE:0;
    desc.Usage = D3D11_USAGE_IMMUTABLE; desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11ShaderResourceView> view;
    if(texture.depth>1) {
        D3D11_TEXTURE3D_DESC volume{};
        volume.Width=texture.width;volume.Height=texture.height;volume.Depth=texture.depth;
        volume.MipLevels=texture.mip_levels;volume.Format=format;
        volume.Usage=D3D11_USAGE_IMMUTABLE;volume.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture3D> resource;
        checked(r.device->CreateTexture3D(&volume,data.data(),&resource),"Volume texture upload");
        checked(r.device->CreateShaderResourceView(resource.Get(),nullptr,&view),"Volume texture view");
    } else {
        ComPtr<ID3D11Texture2D> resource;
        checked(r.device->CreateTexture2D(&desc, data.data(), &resource), "Texture upload");
        checked(r.device->CreateShaderResourceView(resource.Get(), nullptr, &view), "Texture view");
    }
    const auto id = r.store_texture(std::move(view),texture.cubemap?3U:texture.depth>1?2U:1U);
    if (!texture.cubemap && texture.depth == 1) r.texture_sizes[id] = {texture.width, texture.height};
    r.uploaded_bytes.emplace(id,resident_size(texture));
    r.texture_bytes += resident_size(texture);
    return id;
}
void Renderer::prepare(const RenderState& state) {
    auto& r = *impl_;
    if (r.recording) throw std::runtime_error("Prepare pipelines before frame submission");
    validate_fragment(state);
    r.pipeline_for(state);
}
const Renderer::Impl::Pipeline& Renderer::Impl::pipeline_for(const RenderState& state) {
    auto& r = *this;
    const auto key = pipeline_key(state);
    if (auto found = pipelines.find(key); found != pipelines.end()) {
        found->second.last_use = ++pipeline_use;
        return found->second;
    }
    Impl::Pipeline pipeline;
    D3D11_BLEND_DESC blend{};
    auto& output = blend.RenderTarget[0];
    output.BlendEnable = state.blend;
    output.SrcBlend = blend_factor(state.blend_source); output.DestBlend = blend_factor(state.blend_destination);
    output.SrcBlendAlpha = alpha_blend_factor(output.SrcBlend); output.DestBlendAlpha = alpha_blend_factor(output.DestBlend);
    output.BlendOp = output.BlendOpAlpha = blend_op(state.blend_equation);
    if (state.color_mask & ~0x01010101U) throw std::runtime_error("Invalid NV097 color write mask");
    output.RenderTargetWriteMask = ((state.color_mask & 0x10000) ? D3D11_COLOR_WRITE_ENABLE_RED : 0) |
        ((state.color_mask & 0x100) ? D3D11_COLOR_WRITE_ENABLE_GREEN : 0) |
        ((state.color_mask & 1) ? D3D11_COLOR_WRITE_ENABLE_BLUE : 0) |
        ((state.color_mask & 0x1000000) ? D3D11_COLOR_WRITE_ENABLE_ALPHA : 0);
    checked(r.device->CreateBlendState(&blend, &pipeline.blend), "Blend state");
    D3D11_DEPTH_STENCIL_DESC depth{};
    depth.DepthEnable = state.depth_test; depth.DepthWriteMask = state.depth_write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    depth.DepthFunc = comparison(state.depth_function);
    depth.StencilEnable=state.stencil_test;
    if(state.stencil_read_mask>255 || state.stencil_write_mask>255) throw std::runtime_error("Stencil masks must fit eight bits");
    depth.StencilReadMask=static_cast<UINT8>(state.stencil_read_mask); depth.StencilWriteMask=static_cast<UINT8>(state.stencil_write_mask);
    depth.FrontFace = depth.BackFace = {stencil_operation(state.stencil_fail),stencil_operation(state.stencil_depth_fail),
        stencil_operation(state.stencil_pass),comparison(state.stencil_function)};
    checked(r.device->CreateDepthStencilState(&depth, &pipeline.depth), "Depth state");
    D3D11_RASTERIZER_DESC raster{};
    raster.FillMode = D3D11_FILL_SOLID; raster.DepthClipEnable = TRUE;
    raster.CullMode = D3D11_CULL_NONE;
    if (state.cull) {
        if (state.cull_face == 0x404) raster.CullMode = D3D11_CULL_FRONT;
        else if (state.cull_face == 0x405) raster.CullMode = D3D11_CULL_BACK;
        else throw std::runtime_error("Unsupported cull face");
    }
    raster.FrontCounterClockwise = state.front_ccw;
    raster.ScissorEnable=state.scissor_test;
    if(state.polygon_offset) {
        if(!std::isfinite(state.polygon_offset_scale) || !std::isfinite(state.polygon_offset_bias) ||
            std::abs(state.polygon_offset_bias)>=2147483648.0f) throw std::runtime_error("Invalid polygon offset");
        raster.SlopeScaledDepthBias=state.polygon_offset_scale; raster.DepthBias=static_cast<INT>(state.polygon_offset_bias);
    }
    checked(r.device->CreateRasterizerState(&raster, &pipeline.raster), "Rasterizer state");
    for (unsigned i = 0; i < 4; ++i) {
        D3D11_SAMPLER_DESC sampler{};
        const auto filter = state.texture_filter[i], control = state.texture_lod[i];
        const auto min = (filter >> 16) & 255, mag = (filter >> 24) & 15;
        const auto min_type = min == 2 || min == 4 || min == 6 ? D3D11_FILTER_TYPE_LINEAR : D3D11_FILTER_TYPE_POINT;
        const auto mag_type = mag == 2 ? D3D11_FILTER_TYPE_LINEAR : D3D11_FILTER_TYPE_POINT;
        const auto mip_type = min >= 5 ? D3D11_FILTER_TYPE_LINEAR : D3D11_FILTER_TYPE_POINT;
        constexpr auto standard_reduction = 0; // D3D11_FILTER_REDUCTION_TYPE_STANDARD, which DXVK's headers omit.
        sampler.Filter = D3D11_ENCODE_BASIC_FILTER(min_type,mag_type,mip_type,standard_reduction);
        sampler.MipLODBias = (static_cast<int>((filter & 0x1FFF) ^ 0x1000) - 0x1000) / 256.0f;
        sampler.MinLOD = min > 2 ? ((control >> 18) & 0xFFF) / 256.0f : 0;
        sampler.MaxLOD = min > 2 ? std::max(sampler.MinLOD,((control >> 6) & 0xFFF) / 256.0f) : 0;
        sampler.AddressU = address_mode(state.texture_address[i] & 15);
        sampler.AddressV = address_mode((state.texture_address[i] >> 8) & 15);
        sampler.AddressW = address_mode((state.texture_address[i] >> 16) & 15);
        std::ranges::copy(color(state.texture_border_color[i]), sampler.BorderColor);
        sampler.MaxAnisotropy = 1U << ((control >> 4) & 3);
        if (sampler.MaxAnisotropy > 1) sampler.Filter = D3D11_FILTER_ANISOTROPIC;
        sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
        pipeline.filters[i] = sampler;
        const auto native = r.enhanced(sampler);
        checked(r.device->CreateSamplerState(&native, &pipeline.samplers[i]), "Sampler state");
    }
    if (pipelines.size() >= 1024) {
        const auto oldest = std::ranges::min_element(pipelines, {}, [](const auto& item) { return item.second.last_use; });
        if (bound.pipeline == &oldest->second) bound.pipeline = nullptr;
        pipelines.erase(oldest);
    }
    pipeline.last_use = ++pipeline_use;
    return pipelines.emplace(key, std::move(pipeline)).first->second;
}
std::uint32_t Renderer::prepare_program(const VertexProgram& program,bool launch) {
    auto& r=*impl_;
    if(r.recording) throw std::runtime_error("Prepare vertex programs before frame submission");
    const auto key=normalize_vertex_program(program);
    auto& ids = r.program_ids[launch];
    const auto slot = ids.lower_bound(key);
    if (slot != ids.end() && slot->first == key) return slot->second;
    if(r.programs.size()>=1024) throw std::runtime_error("Vertex program cache limit reached");
    const auto binary=shader_binary(launch?ShaderKind::launch:ShaderKind::vertex,&key);
    r.stats.shader_compilations += binary.compiled;
    const auto code=binary.bytes;
    Impl::Program prepared{};
    prepared.launch = launch;
    if (binary.uses_tokens) {
        ++r.stats.general_programs;
        validate_vertex_program(key, launch);
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth=sizeof(key.tokens); desc.Usage=D3D11_USAGE_IMMUTABLE; desc.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
        const D3D11_SUBRESOURCE_DATA initial{key.tokens.data(),0,0};
        checked(r.device->CreateBuffer(&desc,&initial,&prepared.tokens),"NV2A transform instructions");
    }
    if(launch) {
        if (binary.uses_tokens) prepared.compute=r.token_launch;
        else checked(r.device->CreateComputeShader(code.data(),code.size(),nullptr,&prepared.compute),"Transform launch shader");
        if(!r.launch_constants) {
            D3D11_BUFFER_DESC description{};
            description.ByteWidth=sizeof(VertexConstants); description.StructureByteStride=sizeof(Float4);
            description.Usage=D3D11_USAGE_DEFAULT; description.BindFlags=D3D11_BIND_UNORDERED_ACCESS;
            description.MiscFlags=D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            checked(r.device->CreateBuffer(&description,nullptr,&r.launch_constants),"Transform launch context");
            D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
            view.ViewDimension=D3D11_UAV_DIMENSION_BUFFER; view.Buffer.NumElements=192;
            checked(r.device->CreateUnorderedAccessView(r.launch_constants.Get(),&view,&r.launch_output),"Transform context view");
            description.ByteWidth=sizeof(ProgramVertex); description.BindFlags=D3D11_BIND_SHADER_RESOURCE;
            checked(r.device->CreateBuffer(&description,nullptr,&r.launch_inputs),"Transform launch inputs");
            D3D11_SHADER_RESOURCE_VIEW_DESC input{};
            input.ViewDimension=D3D11_SRV_DIMENSION_BUFFER; input.Buffer.NumElements=16;
            checked(r.device->CreateShaderResourceView(r.launch_inputs.Get(),&input,&r.launch_input),"Transform input view");
            description.ByteWidth=sizeof(VertexConstants); description.BindFlags=0;
            description.MiscFlags=0; description.StructureByteStride=0;
            description.Usage=D3D11_USAGE_STAGING; description.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
            checked(r.device->CreateBuffer(&description,nullptr,&r.launch_readback),"Transform launch readback");
        }
    } else if (binary.uses_tokens) {
        prepared.vertex=r.token_vertex; prepared.layout=r.token_layout; prepared.signature=code;
    } else {
        prepared.signature=code;
        checked(r.device->CreateVertexShader(code.data(),code.size(),nullptr,&prepared.vertex),"Translated vertex shader");
        std::array<D3D11_INPUT_ELEMENT_DESC,16> inputs{};
        for(unsigned i=0;i<inputs.size();++i)
            inputs[i]={"TEXCOORD",i,DXGI_FORMAT_R32G32B32A32_FLOAT,0,i*static_cast<UINT>(sizeof(Float4)),D3D11_INPUT_PER_VERTEX_DATA,0};
        checked(r.device->CreateInputLayout(inputs.data(),static_cast<UINT>(inputs.size()),code.data(),code.size(),&prepared.layout),"Program vertex layout");
    }
    r.programs.push_back(std::move(prepared));
    const auto id = static_cast<std::uint32_t>(r.programs.size());
    ids.emplace_hint(slot, key, id);
    return id;
}
std::uint32_t Renderer::prepare_fixed(const FixedTransform& transform) {
    auto& r=*impl_;
    if(r.recording) throw std::runtime_error("Prepare fixed transforms before frame submission");
    validate_fixed_transform(transform);
    for(unsigned i=0;i<r.programs.size();++i) if(r.programs[i].fixed && r.programs[i].fixed_key==transform) return i+1;
    if(r.programs.size()>=1024) throw std::runtime_error("Vertex program cache limit reached");
    Impl::Program prepared{};prepared.fixed=true;prepared.fixed_key=transform;
    prepared.signature=r.fixed_signatures[transform.skin];prepared.vertex=r.fixed_vertices[transform.skin];prepared.layout=r.fixed_layouts[transform.skin];
    r.programs.push_back(std::move(prepared));return static_cast<std::uint32_t>(r.programs.size());
}
std::uint32_t Renderer::prepare_layout(std::uint32_t program,const VertexLayout& attributes) {
    auto& r=*impl_;
    if(r.recording || !program || program>r.programs.size() || r.programs[program-1].launch)
        throw std::runtime_error("Prepare a draw program before its vertex layout");
    for(unsigned i=0;i<r.stream_layouts.size();++i)
        if(r.stream_layouts[i].program==program && r.stream_layouts[i].attributes==attributes) return i+1;
    if(r.stream_layouts.size()>=1024) throw std::runtime_error("Vertex layout cache limit reached");
    Impl::StreamLayout layout{program,attributes,{}};
    std::array<D3D11_INPUT_ELEMENT_DESC,16> inputs{};
    for(unsigned i=0;i<inputs.size();++i) {
        const auto& attribute=attributes[i];
        if(attribute.stream>16 || attribute.offset>2048) throw std::runtime_error("Invalid vertex attribute stream or offset");
        const auto format=attribute.stream==16?AttributeFormat{DXGI_FORMAT_R32G32B32A32_FLOAT,16,16}:attribute_format(attribute.format);
        // Slot zero holds the current (constant) attributes. Pack the real
        // streams after it so each draw binds only the slots its layout reads.
        const auto native_slot = attribute.stream == 16 ? 0U : attribute.stream + 1;
        inputs[i]={"TEXCOORD",i,format.native,native_slot,attribute.stream==16?i*16:attribute.offset,D3D11_INPUT_PER_VERTEX_DATA,0};
        const auto slot = attribute.stream;
        if (slot < 16) {
            layout.required[slot] = std::max(layout.required[slot],attribute.offset+format.bytes);
            layout.fetched[slot] = std::max(layout.fetched[slot],attribute.offset+format.fetched);
            layout.input_formats[i] = attribute.format;
            layout.stream_count = std::max(layout.stream_count,slot+1);
        }
    }
    const auto& code=r.programs[program-1].signature;
    const auto status = r.device->CreateInputLayout(inputs.data(),static_cast<UINT>(inputs.size()),code.data(),code.size(),&layout.native);
    if (FAILED(status)) {
        std::string description = std::format("Native vertex stream layout {} ({} shader)", program,
            r.programs[program - 1].fixed ? "fixed" : "programmable");
        for (unsigned i = 0; i < inputs.size(); ++i) {
            const auto& attribute = attributes[i];
            if (attribute.stream == 16) continue;
            UINT support = 0;
            r.device->CheckFormatSupport(inputs[i].Format, &support);
            description += std::format(" v{}=slot{}/offset{}/format{:02X}{}", i, attribute.stream, attribute.offset,
                attribute.format, support & D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER ? "" : " [unavailable]");
        }
        checked(status, description);
    }
    r.stream_layouts.push_back(std::move(layout));return static_cast<std::uint32_t>(r.stream_layouts.size());
}
void Renderer::launch_program(std::uint32_t program,VertexConstants& constants,const ProgramVertex& input) {
    auto& r=*impl_;
    if(r.recording || !program || program>r.programs.size() || !r.programs[program-1].launch)
        throw std::runtime_error("Launch a prepared transform outside frame submission");
    r.context->UpdateSubresource(r.launch_constants.Get(),0,nullptr,constants.data(),0,0);
    r.context->UpdateSubresource(r.launch_inputs.Get(),0,nullptr,input.attributes.data(),0,0);
    auto output=r.launch_output.Get(); auto inputs=r.launch_input.Get();
    r.context->CSSetUnorderedAccessViews(0,1,&output,nullptr);
    r.context->CSSetShaderResources(0,1,&inputs);
    auto tokens=r.programs[program-1].tokens.Get();
    r.context->CSSetConstantBuffers(2,1,&tokens);
    r.context->CSSetShader(r.programs[program-1].compute.Get(),nullptr,0);
    r.context->Dispatch(1,1,1);
    ID3D11UnorderedAccessView* no_output=nullptr; ID3D11ShaderResourceView* no_input=nullptr;
    r.context->CSSetUnorderedAccessViews(0,1,&no_output,nullptr); r.context->CSSetShaderResources(0,1,&no_input);
    r.context->CSSetShader(nullptr,nullptr,0);
    r.context->CopyResource(r.launch_readback.Get(),r.launch_constants.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    checked(r.context->Map(r.launch_readback.Get(),0,D3D11_MAP_READ,0,&mapped),"Transform context readback");
    std::memcpy(constants.data(),mapped.pData,sizeof(constants)); r.context->Unmap(r.launch_readback.Get(),0);
}
void Renderer::clear(std::uint32_t argb, float depth) {
    auto& r = *impl_;
    if (!std::isfinite(depth) || depth < 0 || depth > 1) throw std::runtime_error("Invalid clear depth");
    clear_color(r.current_target,argb);
    r.context->ClearDepthStencilView(r.dsv.Get(),D3D11_CLEAR_DEPTH|
        (r.targets.at(r.current_target).depth_format==SurfaceDepth::z16?0:D3D11_CLEAR_STENCIL),depth,0);
    if(!r.recording) r.ended=true;
}
void Renderer::clear_color(std::uint32_t target,std::uint32_t argb) {
    auto& r=*impl_;
    const auto rgba=color(argb);
    auto& image=*r.targets.at(target).image;
    r.context->ClearRenderTargetView(image.target.Get(),rgba.data());
    image.dirty=true;
}
void Renderer::clear_buffers(std::uint32_t flags,std::uint32_t argb,float depth,std::uint8_t stencil,
                             std::span<const std::int32_t> rectangle) {
    auto& r=*impl_;
    if(flags&~0xF3U) throw std::runtime_error("Invalid clear channel flags");
    if(r.targets.at(r.current_target).depth_format==SurfaceDepth::z16) flags&=~2U;
    if(!std::isfinite(depth) || depth<0 || depth>1) throw std::runtime_error("Invalid clear depth");
    if(!rectangle.empty() && rectangle.size()!=4) throw std::runtime_error("A clear rectangle requires four coordinates");
    const D3D11_RECT bounds=rectangle.empty()?D3D11_RECT{0,0,LONG(r.width),LONG(r.height)}:
        D3D11_RECT{std::clamp<LONG>(rectangle[0],0,r.width),std::clamp<LONG>(rectangle[1],0,r.height),
                   std::clamp<LONG>(rectangle[2],0,r.width),std::clamp<LONG>(rectangle[3],0,r.height)};
    if(!flags || bounds.left>=bounds.right || bounds.top>=bounds.bottom) return;
    if(bounds.left || bounds.top || bounds.right!=LONG(r.width) || bounds.bottom!=LONG(r.height) ||
        ((flags&0xF0U)!=0 && (flags&0xF0U)!=0xF0U)) {
        // One precompiled pass replaces only the requested channels and pixels.
        // Its state is independent of the preceding game's blend/depth/scissor.
        const std::array<Float4,2> constants{color(argb),Float4{depth,0,0,0}};
        D3D11_MAPPED_SUBRESOURCE mapped{};
        checked(r.context->Map(r.clear_constants.Get(),0,D3D11_MAP_WRITE_DISCARD,0,&mapped),"Clear constants");
        std::memcpy(mapped.pData,constants.data(),sizeof(constants));r.context->Unmap(r.clear_constants.Get(),0);
        r.unbind_textures();auto target=r.rtv.Get();r.context->OMSetRenderTargets(1,&target,r.dsv.Get());
        const auto s=LONG(r.scale);
        const D3D11_VIEWPORT viewport{0,0,float(r.width*r.scale),float(r.height*r.scale),0,1};
        const D3D11_RECT pixels{bounds.left*s,bounds.top*s,bounds.right*s,bounds.bottom*s};
        r.current_image->dirty=true;
        r.context->RSSetViewports(1,&viewport);r.context->RSSetScissorRects(1,&pixels);r.context->RSSetState(r.clear_raster.Get());
        r.context->OMSetBlendState(r.clear_blends[(flags>>4)&15].Get(),nullptr,UINT_MAX);
        r.context->OMSetDepthStencilState(r.clear_depths[flags&3].Get(),stencil);
        r.context->IASetInputLayout(nullptr);r.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        r.context->VSSetShader(r.clear_vs.Get(),nullptr,0);r.context->PSSetShader(r.clear_ps.Get(),nullptr,0);
        auto buffer=r.clear_constants.Get();r.context->VSSetConstantBuffers(0,1,&buffer);r.context->PSSetConstantBuffers(0,1,&buffer);
        r.context->Draw(3,0);if(!r.recording) r.ended=true;return;
    }
    if(flags&0xF0U) clear_color(r.current_target,argb);
    const auto mask=((flags&1)?D3D11_CLEAR_DEPTH:0)|((flags&2)?D3D11_CLEAR_STENCIL:0);
    if(mask) r.context->ClearDepthStencilView(r.dsv.Get(),mask,depth,stencil);
    if(!r.recording) r.ended=true;
}
void Renderer::begin(std::uint32_t argb, float depth, bool clear_target) {
    auto& r = *impl_;
    if (r.recording) throw std::runtime_error("Frame already begun");
    if(clear_target) clear(argb, depth);
    r.stats.draws = r.stats.vertices = r.stats.vertex_bytes = 0; r.stats.gpu_ms = 0; r.stats.gpu_timing_valid = false;
    r.collect_timings();r.timing_index=static_cast<unsigned>(r.timings.size());++r.frame_id;
    for(unsigned index=0;!r.window && index<r.timings.size();++index) if(!r.timings[index].pending) {
        r.timing_index=index;auto& timing=r.timings[index];timing.frame=r.frame_id;
        r.context->Begin(timing.timer.Get());r.context->End(timing.start.Get());break;
    }
    r.recording = true; r.ended = false;
    if (std::exchange(r.geometry_bound, false)) r.context->GSSetShader(nullptr, nullptr, 0);
    r.bound = {};
    auto target = r.rtv.Get();
    r.context->OMSetRenderTargets(1, &target, r.dsv.Get());
    const D3D11_VIEWPORT viewport{0, 0, float(r.width * r.scale), float(r.height * r.scale), 0, 1};
    r.context->RSSetViewports(1, &viewport);
}
void Renderer::clear_stencil(std::uint8_t value) {
    if(impl_->targets.at(impl_->current_target).depth_format!=SurfaceDepth::z16)
        impl_->context->ClearDepthStencilView(impl_->dsv.Get(),D3D11_CLEAR_STENCIL,1,value);
}
void Renderer::draw(const RenderState& state,std::span<const Vertex> vertices,std::span<const std::uint32_t> indices) {
    impl_->draw(state,std::as_bytes(vertices),vertices.size(),indices);
}
void Renderer::draw_program(const RenderState& state,std::uint32_t program,const VertexConstants& constants,
                            const ProgramView& view,std::span<const ProgramVertex> vertices,std::span<const std::uint32_t> indices) {
    auto& r=*impl_;
    if(!program || program>r.programs.size() || r.programs[program-1].launch) throw std::runtime_error("Vertex program was not prepared");
    if(!std::isfinite(view.depth_scale) || view.depth_scale<=0) throw std::runtime_error("Invalid vertex depth scale");
    unsigned mode=0;
    if(state.fog_enable) switch(state.fog_mode) {
    case 0x2601:case 0x0804:mode=0;break;
    case 0x0800:case 0x0802:mode=1;break;
    case 0x0801:case 0x0803:mode=2;break;
    default:throw std::runtime_error(std::format("Unsupported NV2A fog mode 0x{:X}",state.fog_mode));
    }
    const bool absolute=state.fog_mode==0x0802 || state.fog_mode==0x0803 || state.fog_mode==0x0804;
    ProgramUniforms uniforms{constants,{2.0f/r.width,2.0f/r.height,1/view.depth_scale,view.subpixel_bias+r.center_offset()},
        {state.fog_parameters[0],state.fog_parameters[1],float(mode),state.fog_enable?(absolute?2.0f:1.0f):0.0f},view.texture_scales};
    uniforms.horizontal_scale = view.horizontal_scale;
    uniforms.horizontal_offset = view.horizontal_offset;
    r.draw(state,std::as_bytes(vertices),vertices.size(),indices,&r.programs[program-1],&uniforms);
}
void Renderer::draw_streams(const RenderState& state,std::uint32_t layout,const VertexConstants& constants,const ProgramView& view,
                            std::span<const VertexStream> streams,const ProgramVertex& current,std::uint32_t count,
                            std::span<const std::uint32_t> indices) {
    auto& r=*impl_;
    if(!layout || layout>r.stream_layouts.size() || streams.size()>16) throw std::runtime_error("Native vertex streams were not prepared");
    if(!std::isfinite(view.depth_scale) || view.depth_scale<=0) throw std::runtime_error("Invalid vertex depth scale");
    const auto& prepared=r.stream_layouts[layout-1];
    unsigned mode=0;
    if(state.fog_enable) switch(state.fog_mode) {
    case 0x2601:case 0x0804:mode=0;break;case 0x0800:case 0x0802:mode=1;break;case 0x0801:case 0x0803:mode=2;break;
    default:throw std::runtime_error(std::format("Unsupported NV2A fog mode 0x{:X}",state.fog_mode));
    }
    const bool absolute=state.fog_mode==0x0802 || state.fog_mode==0x0803 || state.fog_mode==0x0804;
    ProgramUniforms uniforms{constants,{2.0f/r.width,2.0f/r.height,1/view.depth_scale,view.subpixel_bias+r.center_offset()},
        {state.fog_parameters[0],state.fog_parameters[1],float(mode),state.fog_enable?(absolute?2.0f:1.0f):0.0f},view.texture_scales};
    uniforms.horizontal_scale = view.horizontal_scale;
    uniforms.horizontal_offset = view.horizontal_offset;
    uniforms.input_formats = prepared.input_formats;
    const Impl::StreamDraw source{prepared,streams,current};
    r.draw(state,{},count,indices,&r.programs[prepared.program-1],&uniforms,&source);
}
void Renderer::Impl::draw(const RenderState& state,Bytes vertex_bytes,std::size_t vertex_count,
                          std::span<const std::uint32_t> input_indices,const Program* program,ProgramUniforms* uniforms,const StreamDraw* streams) {
    auto& r = *this;
    if (!r.recording) throw std::runtime_error("Begin a frame before drawing");
    if (!vertex_count || vertex_count > Impl::max_vertices || input_indices.size() > Impl::max_vertices)
        throw std::runtime_error("Draw exceeds bounded vertex/index buffers");
    const auto& pipeline = pipeline_for(state);
    for (const auto index : input_indices) if (index >= vertex_count) throw std::runtime_error("Vertex index outside draw");
    const auto count = input_indices.empty() ? vertex_count : input_indices.size();
    D3D11_PRIMITIVE_TOPOLOGY topology;
    auto indices = input_indices;
    r.converted.clear();
    const auto index = [&](std::size_t n) { return input_indices.empty() ? static_cast<std::uint32_t>(n) : input_indices[n]; };
    const auto triangle = [&](std::size_t a, std::size_t b, std::size_t c) {
        r.converted.push_back(index(a)); r.converted.push_back(index(b)); r.converted.push_back(index(c));
    };
    // NV097 discards unfinished primitives at End, as D3D11 does for its
    // native topologies. Only convert complete primitives for the others.
    switch (state.primitive) {
    case 1: topology = D3D11_PRIMITIVE_TOPOLOGY_POINTLIST; break;
    case 2: topology = D3D11_PRIMITIVE_TOPOLOGY_LINELIST; break;
    case 3:
        if (count < 2) return;
        topology = D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP;
        for (std::size_t n = 0; n < count; ++n) r.converted.push_back(index(n));
        r.converted.push_back(index(0)); indices = r.converted; break;
    case 4: topology = D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP; break;
    case 5: topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST; break;
    case 6: topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; break;
    case 7: case 10:
        topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        if (count < 3) return;
        for (std::size_t n = 2; n < count; ++n) triangle(0, n - 1, n);
        indices = r.converted; break;
    case 8:
        if (count < 4) return;
        topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        for (std::size_t n = 0; n + 3 < count; n += 4) { triangle(n, n + 1, n + 2); triangle(n, n + 2, n + 3); }
        indices = r.converted; break;
    case 9:
        if (count < 4) return;
        topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        for (std::size_t n = 2; n + 1 < count; n += 2) { triangle(n - 2, n - 1, n + 1); triangle(n - 2, n + 1, n); }
        indices = r.converted; break;
    default: throw std::runtime_error("Unsupported NV097 primitive: " + hex32(state.primitive));
    }
    if (indices.size() > Impl::max_indices) throw std::runtime_error("Converted indices exceed buffer limit");
    const auto upload = [&](ID3D11Buffer* buffer, const auto& values, auto& previous) {
        if (previous && std::memcmp(&*previous, &values, sizeof(values)) == 0) return;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        checked(r.context->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "Buffer map");
        std::memcpy(mapped.pData, &values, sizeof(values)); r.context->Unmap(buffer, 0);
        previous = values;
    };
    Constants constants{};
    for (unsigned i = 0; i < 8; ++i) {
        constants.factor0[i] = color(state.factor0[i]); constants.factor1[i] = color(state.factor1[i]);
        constants.combiners[i]={state.color_inputs[i],state.alpha_inputs[i],state.color_outputs[i],state.alpha_outputs[i]};
    }
    constants.final0 = color(state.final_factors[0]); constants.final1 = color(state.final_factors[1]);
    constants.fog = color(state.fog_color); constants.alpha[0] = float(state.alpha_reference & 255);
    constants.controls={state.combiner_control,state.final_inputs[0],state.final_inputs[1],state.alpha_test?state.alpha_function:0x207};
    std::array<ID3D11ShaderResourceView*, 12> views{};
    std::array<ID3D11ShaderResourceView*, 4> refinements{};
    bool preview_hud=false;
    std::array<ID3D11SamplerState*, 4> samplers{};
    for (unsigned i = 0; i < 4; ++i) {
        const auto mode=state.texture_modes[i];
        const bool sampled=mode && mode!=4 && mode!=5;
        if (sampled && (!state.textures[i] || state.textures[i] >= r.textures.size() || !r.textures[state.textures[i]]))
            throw std::runtime_error("Enabled texture is not uploaded");
        if(sampled && r.target_images[state.textures[i]]==r.current_image)
            throw std::runtime_error("Copy the active render target before sampling its contents");
        if(sampled && r.texture_dimensions[state.textures[i]]!=(mode==3?3U:mode==2?2U:1U))
            throw std::runtime_error("Texture resource dimension does not match its shader mode");
        auto sample_flags=std::uint32_t(state.alpha_kill[i]) | (std::uint32_t(state.texture_alpha_one[i])<<1);
        if(sampled) {
            // A multisampled surface is read through its resolve.
            if(auto* image=r.target_images[state.textures[i]]; image && image->dirty) r.resolve(*image);
            views[i+(mode==3?4:mode==2?8:0)] = r.sampled_view(state.textures[i],sample_flags,refinements[i]);
            preview_hud|=(sample_flags&4u)!=0;
        }
        constants.stages[i]={mode,state.texture_sources[i],state.texture_clip[i],sample_flags};
        samplers[i] = pipeline.samplers[i].Get();
    }
    std::array<UINT,17> stream_offsets{},stream_strides{};
    UINT vertex_offset{};
    if(streams) {
        const auto& layout = streams->layout;
        const auto& required = layout.required;
        const auto& fetched = layout.fetched;
        if (streams->streams.size() < layout.stream_count) throw std::runtime_error("Missing vertex attribute stream");
        std::size_t total=sizeof(ProgramVertex);
        for(unsigned i=0;i<streams->streams.size();++i) if(required[i]) {
            const auto& source=streams->streams[i];
            if(source.stride>2048 || (source.stride && required[i]>source.stride) ||
                source.bytes.size()<(vertex_count-1)*source.stride+required[i]) throw std::runtime_error("Vertex stream stride or storage is too small");
            total=(total+15)&~std::size_t(15);stream_offsets[i+1]=static_cast<UINT>(total);
            const auto stride = std::max(source.stride, fetched[i]);
            // Each native vertex starts on a DWORD boundary, including when
            // a packed Xbox record is split across multiple input slots.
            stream_strides[i+1] = source.stride ? (stride + 3U) & ~3U : 0;
            total+=source.stride?vertex_count*stream_strides[i+1]:fetched[i];
        }
        if(total>vertex_capacity) throw std::runtime_error("Native vertex streams exceed upload storage");
        r.stats.vertex_bytes+=total;
        auto* destination=r.map_append(r.vertices.Get(),vertex_capacity,r.vertex_cursor,static_cast<UINT>(total),vertex_offset);
        std::memcpy(destination,&streams->current,sizeof(ProgramVertex));
        for(unsigned i=0;i<streams->streams.size();++i) if(required[i]) {
            const auto& source=streams->streams[i];auto* output=destination+stream_offsets[i+1];
            const auto stride=stream_strides[i+1];
            const auto size=source.stride?vertex_count*stride:fetched[i];
            const auto copied=std::min(size,source.bytes.size());
            if(!source.stride || stride==source.stride) {
                std::memcpy(output,source.bytes.data(),copied);if(copied<size) std::memset(output+copied,0,size-copied);
            } else for(std::size_t n=0;n<vertex_count;++n) {
                const auto bytes=std::min<std::size_t>(source.stride,source.bytes.size()-n*source.stride);
                std::memcpy(output+n*stride,source.bytes.data()+n*source.stride,bytes);
                std::memset(output+n*stride+bytes,0,stride-bytes);
            }
        }
        r.context->Unmap(r.vertices.Get(),0);
        for (auto& offset : std::span(stream_offsets).first(layout.stream_count+1)) offset += vertex_offset;
    } else {
        auto* data=r.map_append(r.vertices.Get(),vertex_capacity,r.vertex_cursor,static_cast<UINT>(vertex_bytes.size()),vertex_offset);
        std::memcpy(data,vertex_bytes.data(),vertex_bytes.size());
        r.context->Unmap(r.vertices.Get(),0);
        r.stats.vertex_bytes+=vertex_bytes.size();
    }
    upload(r.factor_buffer.Get(), constants, r.uploaded_factors);
    if(uniforms) {
        auto& values=*uniforms;
        if(program->fixed) {
            const auto& fixed=program->fixed_key;
            values.fixed_flags={std::uint32_t(fixed.normalize),std::uint32_t(fixed.fog),fixed.fog_source,
                                std::uint32_t(fixed.lighting)};values.fixed_texgen=fixed.texgen;
            for(unsigned i=0;i<4;++i) values.fixed_matrices[i]=fixed.texture_matrix[i];
        }
        upload(r.program_constants.Get(),values,r.uploaded_program);
    }
    const UINT stride = static_cast<UINT>(program?sizeof(ProgramVertex):sizeof(Vertex));
    auto vertex_buffer = r.vertices.Get();
    if(streams) {
        std::array<ID3D11Buffer*,17> buffers{};buffers.fill(vertex_buffer);
        r.context->IASetVertexBuffers(0,streams->layout.stream_count+1,buffers.data(),stream_strides.data(),stream_offsets.data());
    } else r.context->IASetVertexBuffers(0, 1, &vertex_buffer, &stride, &vertex_offset);
    const auto simple=simple_combiner(state);
    const auto layout = streams?streams->layout.native.Get():program?program->layout.Get():r.layout.Get();
    const auto vertex = program?program->vertex.Get():r.vs.Get();
    const auto pixel = preview_hud?r.hud_preview.Get():simple<r.simple_combiners.size()?
        r.simple_combiners[simple].Get():r.combiners[state.combiner_control&255].Get();
    auto& bound = r.bound;
    if (!bound.pipeline) {
        auto program_buffer = r.program_constants.Get(), factor_buffer = r.factor_buffer.Get();
        r.context->VSSetConstantBuffers(1,1,&program_buffer);
        r.context->PSSetConstantBuffers(0,1,&factor_buffer);
    }
    auto tokens=program?program->tokens.Get():nullptr;
    if (std::exchange(bound.tokens,tokens)!=tokens) r.context->VSSetConstantBuffers(2,1,&tokens);
    if (std::exchange(bound.layout,layout)!=layout) r.context->IASetInputLayout(layout);
    if (std::exchange(bound.topology,topology)!=topology) r.context->IASetPrimitiveTopology(topology);
    // Above 1x, lines keep the width of one guest pixel.
    const bool wide=r.scale>1 && (topology==D3D11_PRIMITIVE_TOPOLOGY_LINELIST || topology==D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP);
    if (wide && r.line_surface!=std::array{r.width,r.height}) {
        const std::array<float,4> pixel{2.0f/r.width,-2.0f/r.height,0,0};
        r.context->UpdateSubresource(r.line_constants.Get(),0,nullptr,pixel.data(),0,0);
        r.line_surface={r.width,r.height};
    }
    const auto geometry=wide?r.line_gs.Get():nullptr;
    if (std::exchange(bound.geometry,geometry)!=geometry) {
        r.context->GSSetShader(geometry,nullptr,0);
        if (geometry) {auto constants=r.line_constants.Get();r.context->GSSetConstantBuffers(0,1,&constants);}
        r.geometry_bound=geometry!=nullptr;
    }
    if (std::exchange(bound.vertex,vertex)!=vertex) r.context->VSSetShader(vertex,nullptr,0);
    if (std::exchange(bound.pixel,pixel)!=pixel) r.context->PSSetShader(pixel,nullptr,0);
    if (!bound.pipeline || bound.textures!=views) {
        r.context->PSSetShaderResources(0,static_cast<UINT>(views.size()),views.data());
        bound.textures=views;
    }
    if(preview_hud || bound.hud_preview_bound) {
        r.context->PSSetShaderResources(12,static_cast<UINT>(refinements.size()),refinements.data());
        bound.hud_preview_bound=preview_hud;
    }
    if (bound.pipeline!=&pipeline || bound.stencil_reference!=state.stencil_reference) {
        r.context->OMSetDepthStencilState(pipeline.depth.Get(),state.stencil_reference);
        bound.stencil_reference=state.stencil_reference;
    }
    if (bound.pipeline!=&pipeline) {
        r.context->PSSetSamplers(0,4,samplers.data());
        r.context->OMSetBlendState(pipeline.blend.Get(),nullptr,~0U);
        r.context->RSSetState(pipeline.raster.Get());
        bound.pipeline=&pipeline;
    }
    if(state.scissor_test) {
        const auto s=LONG(r.scale);
        const D3D11_RECT rect{state.scissor[0]*s,state.scissor[1]*s,state.scissor[2]*s,state.scissor[3]*s};
        if(rect.right<rect.left || rect.bottom<rect.top) throw std::runtime_error("Invalid scissor rectangle");
        r.context->RSSetScissorRects(1,&rect);
    }
    r.current_image->dirty=true;
    if (indices.empty()) r.context->Draw(static_cast<UINT>(vertex_count), 0);
    else {
        UINT index_offset;
        auto* data=r.map_append(r.index_buffer.Get(),index_capacity,r.index_cursor,static_cast<UINT>(indices.size_bytes()),index_offset);
        std::memcpy(data,indices.data(),indices.size_bytes());
        r.context->Unmap(r.index_buffer.Get(),0);
        r.context->IASetIndexBuffer(r.index_buffer.Get(), DXGI_FORMAT_R32_UINT, index_offset);
        r.context->DrawIndexed(static_cast<UINT>(indices.size()), 0, 0);
    }
    ++r.stats.draws; r.stats.vertices += count;
}
void Renderer::end() {
    auto& r = *impl_;
    if (!r.recording) throw std::runtime_error("No frame to end");
    if(r.timing_index<r.timings.size()) {
        auto& timing=r.timings[r.timing_index];r.context->End(timing.finish.Get());r.context->End(timing.timer.Get());timing.pending=true;
    }
    r.recording = false; r.ended = true;
}
// The display ignores alpha, which blended draws leave behind.
static void make_opaque(Image& image) {
    for (std::size_t i = 3; i < image.rgba.size(); i += 4) image.rgba[i] = std::byte{255};
}
Image Renderer::readback(bool main_target) {
    auto& r = *impl_;
    if (!r.ended || r.recording) throw std::runtime_error("End a frame before reading back");
    const auto& target = r.targets.at(main_target ? 0 : r.current_target);
    Image image{target.width, target.height, std::vector<std::byte>(std::size_t(target.width) * target.height * 4)};
    // Captures keep guest resolution at every internal resolution.
    const auto source = r.native_image(target).first;
    D3D11_TEXTURE2D_DESC description{};
    if (r.readback_staging) r.readback_staging->GetDesc(&description);
    if (!r.readback_staging || description.Width != target.width || description.Height != target.height ||
        description.Format != target.image->format) {
        description = {};
        description.Width = target.width; description.Height = target.height;
        description.MipLevels = description.ArraySize = 1; description.Format = target.image->format;
        description.SampleDesc.Count = 1; description.Usage = D3D11_USAGE_STAGING; description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        checked(r.device->CreateTexture2D(&description, nullptr, r.readback_staging.ReleaseAndGetAddressOf()), "Readback target");
    }
    const auto staging = r.readback_staging.Get();
    r.context->CopyResource(staging, source);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    checked(r.context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped), "Frame readback");
    const bool rgb565=target.color_format==SurfaceColor::rgb565;
    for(unsigned y=0;y<target.height;++y) {
        const auto* row=static_cast<const std::byte*>(mapped.pData)+std::size_t(y)*mapped.RowPitch;
        auto* pixels=image.rgba.data()+std::size_t(y)*target.width*4;
        if(!rgb565) std::memcpy(pixels,row,std::size_t(target.width)*4);
        else for(unsigned x=0;x<target.width;++x) {
            std::uint16_t value;std::memcpy(&value,row+x*2,2);
            pixels[x*4]=std::byte((((value>>11)&31)*255+15)/31);
            pixels[x*4+1]=std::byte((((value>>5)&63)*255+31)/63);
            pixels[x*4+2]=std::byte(((value&31)*255+15)/31);pixels[x*4+3]=std::byte{255};
        }
    }
    if(main_target) make_opaque(image);
    r.context->Unmap(staging, 0);
    if (r.scale > 1) { auto view = r.rtv.Get(); r.context->OMSetRenderTargets(1, &view, r.dsv.Get()); }
    r.collect_timings();
    return image;
}
Image Renderer::read_display() {
    auto& r=*impl_;
    if(!r.displaying || !r.swapchain) throw std::runtime_error("Display a frame before reading the window image");
    ComPtr<ID3D11Texture2D> buffer,staging;
    checked(r.swapchain->GetBuffer(0,IID_PPV_ARGS(&buffer)),"Window image");
    D3D11_TEXTURE2D_DESC description{};buffer->GetDesc(&description);
    description.Usage=D3D11_USAGE_STAGING;description.BindFlags=0;description.MiscFlags=0;description.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    checked(r.device->CreateTexture2D(&description,nullptr,&staging),"Window readback storage");
    r.context->CopyResource(staging.Get(),buffer.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};checked(r.context->Map(staging.Get(),0,D3D11_MAP_READ,0,&mapped),"Window readback");
    Image image{description.Width,description.Height,std::vector<std::byte>(std::size_t(description.Width)*description.Height*4)};
    for(unsigned y=0;y<image.height;++y) std::memcpy(image.rgba.data()+std::size_t(y)*image.width*4,
        static_cast<const std::byte*>(mapped.pData)+std::size_t(y)*mapped.RowPitch,std::size_t(image.width)*4);
    r.context->Unmap(staging.Get(),0);make_opaque(image);return image;
}
RenderStats Renderer::stats() const {
    auto stats = impl_->stats;
    stats.hud_queued = impl_->upscaler ? impl_->upscaler->queued() : 0;
    stats.hud_bytes = impl_->enlarged_bytes;
    return stats;
}
std::string Renderer::adapter() const { return impl_->adapter; }
std::array<std::uint32_t, 2> Renderer::scanout_size() const {
    const auto& main = impl_->targets.at(0);
    return {main.width, main.height};
}
std::array<std::uint32_t, 2> Renderer::render_size() const {
    const auto& main = impl_->targets.at(0);
    return {main.width * impl_->scale, main.height * impl_->scale};
}
std::array<std::uint32_t, 2> Renderer::display_size() const { return {impl_->window_width, impl_->window_height}; }
void Renderer::enhance(const RenderEnhancements& request) { impl_->requested = request; }
RenderEnhancements Renderer::enhancements() const {
    const auto& r = *impl_;
    return {int(r.scale), int(r.samples), int(r.anisotropy), r.fxaa, r.hud_factor != 0};
}
int Renderer::max_samples() const { return int(impl_->sample_limit); }
std::string Renderer::take_enhancement_error() { return std::exchange(impl_->enhancement_error, {}); }
void Renderer::Impl::apply_enhancements() {
    if (requested == last_request) return;
    last_request = requested;
    const auto power = [](int value, int limit) { return std::bit_floor(static_cast<UINT>(std::clamp(value, 1, limit))); };
    auto next_scale = static_cast<UINT>(std::clamp(requested.scale, 1, 6));
    const auto next_samples = power(requested.samples, int(sample_limit));
    const auto next_samples565 = std::min(next_samples, sample_limit565);
    std::uint32_t largest = 1;
    for (const auto& [id, surface] : targets) largest = std::max({largest, surface.width, surface.height});
    while (next_scale > 1 && largest * next_scale > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) --next_scale;
    enhancement_error.clear();
    if (next_scale < static_cast<UINT>(requested.scale))
        enhancement_error = std::format("Internal resolution is limited to {}x by the graphics adapter.", next_scale);
    else if (next_samples < static_cast<UINT>(requested.samples))
        enhancement_error = sample_limit > 1 ? std::format("The graphics adapter supports up to {}x MSAA.", sample_limit)
                                             : std::string("The graphics adapter does not support MSAA.");
    fxaa = requested.fxaa;
    if (next_scale != scale || next_samples != samples || next_samples565 != samples565) {
        // Build every surface before releasing the current ones, so a failure
        // keeps the game running at its previous internal resolution.
        const auto previous = std::array{scale, samples, samples565};
        scale = next_scale; samples = next_samples; samples565 = next_samples565;
        std::map<std::uint32_t, FrameTarget> rebuilt;
        std::map<ColorImage*, FrameTarget*> images;
        try {
            for (const auto& [id, surface] : targets) {
                const auto alias = images.find(surface.image.get());
                auto output = make_target(surface.width, surface.height, surface.color_format, surface.depth_format,
                                          alias == images.end() ? nullptr : alias->second, id == 0);
                auto& placed = rebuilt.emplace(id, std::move(output)).first->second;
                if (alias == images.end()) images.emplace(surface.image.get(), &placed);
            }
        } catch (const std::exception& error) {
            std::tie(scale, samples, samples565) = std::tuple{previous[0], previous[1], previous[2]};
            enhancement_error = std::string("Could not change the internal resolution: ") + error.what();
            configure_hud();
            return;
        }
        // Carry color across; depth and stencil restart cleared, as after a
        // frame. Surfaces the game keeps between frames hold only color.
        for (const auto& [old, surface] : images) {
            resolve(*old);
            const auto w = surface->width * scale, h = surface->height * scale;
            blit(surface->image->target.Get(), old->view.Get(), {0, 0, float(w), float(h), 0, 1}, {0, 0, LONG(w), LONG(h)});
            surface->image->dirty = true;
        }
        for (const auto& [id, surface] : rebuilt)
            context->ClearDepthStencilView(surface.depth_view.Get(),
                D3D11_CLEAR_DEPTH | (surface.depth_format == SurfaceDepth::z16 ? 0 : D3D11_CLEAR_STENCIL), 1, 0);
        targets = std::move(rebuilt);
        for (const auto& [id, surface] : targets) if (id) { textures[id] = surface.image->view; target_images[id] = surface.image.get(); }
        native_copy = {}; fxaa_image = {}; readback_staging.Reset();
        select_target(current_target);
    }
    const auto next_anisotropy = power(requested.anisotropy, 16);
    if (next_anisotropy != anisotropy) {
        anisotropy = next_anisotropy;
        for (auto& [key, pipeline] : pipelines) for (unsigned i = 0; i < pipeline.samplers.size(); ++i) {
            const auto sampler = enhanced(pipeline.filters[i]);
            checked(device->CreateSamplerState(&sampler, pipeline.samplers[i].ReleaseAndGetAddressOf()), "Sampler state");
        }
        unbind_textures();
    }
    configure_hud();
}
std::vector<std::string> Renderer::errors() const {
    std::vector<std::string> messages;
    const auto& queue = impl_->info;
    if (!queue) return messages;
    for (UINT64 i = 0; i < queue->GetNumStoredMessagesAllowedByRetrievalFilter(); ++i) {
        SIZE_T size = 0;
        checked(queue->GetMessage(i, nullptr, &size), "Debug message size");
        std::vector<std::byte> storage(size);
        const auto message = reinterpret_cast<D3D11_MESSAGE*>(storage.data());
        checked(queue->GetMessage(i, message, &size), "Debug message");
        if (message->Severity <= D3D11_MESSAGE_SEVERITY_WARNING)
            messages.emplace_back(message->pDescription, message->DescriptionByteLength - 1);
    }
    return messages;
}
}

