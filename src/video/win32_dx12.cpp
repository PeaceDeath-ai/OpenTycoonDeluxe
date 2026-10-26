/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file win32_dx12.cpp Implementation of DirectX 12 HDR Video Driver with Dynamic Weather. */

#include "../stdafx.h"
#include "../openttd.h"
#include "../error_func.h"
#include "../gfx_func.h"
#include "../blitter/factory.hpp"
#include "../core/math_func.hpp"
#include "../framerate_type.h"
#include "../palette_func.h"
#include "../window_func.h"
#include "../core/geometry_func.hpp"
#include "../timer/timer_game_calendar.h"
#include "../timer/timer_game_tick.h"
#include "win32_dx12.h"

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

static FVideoDriver_Win32DX12 iFVideoDriver_Win32DX12;

// Embedded fallback HLSL shader in case dx12_shaders.hlsl is not present on disk
static const char s_embedded_hlsl[] = R"(
cbuffer WeatherConstants : register(b0)
{
    float c_time;
    float c_time_of_day;
    float c_weather_type;
    float c_weather_intensity;
    float c_wind_speed;
    float c_lightning_flash;
    float2 c_screen_size;
    uint  c_hdr_mode;
    uint  c_is_8bpp;
    float c_hdr_peak_nits;
    float c_bloom_intensity;
    float c_cloud_density;
    float c_fog_density;
    float2 c_camera_offset;
    float c_season_autumn;
    float c_season_snow;
    float c_heat_haze_intensity;
    float c_unused_pad;
};

Texture2D<float4> g_texGame : register(t0);
Texture2D<float4> g_texPalette : register(t1);
Texture2D<uint>   g_texGame8bpp : register(t2);

SamplerState g_samplerPoint : register(s0);
SamplerState g_samplerLinear : register(s1);

struct VSOutput
{
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VSOutput VSMain(uint vertexId : SV_VertexID)
{
    VSOutput output;
    float2 uv = float2((vertexId << 1) & 2, vertexId & 2);
    output.uv = uv;
    output.pos = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return output;
}

float Hash21(float2 p)
{
    p = frac(p * float2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return frac(p.x * p.y);
}

float Noise2D(float2 p)
{
    float2 i = floor(p);
    float2 f = frac(p);
    f = f * f * (3.0f - 2.0f * f);
    float a = Hash21(i);
    float b = Hash21(i + float2(1.0f, 0.0f));
    float c = Hash21(i + float2(0.0f, 1.0f));
    float d = Hash21(i + float2(1.0f, 1.0f));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

float FBM(float2 p)
{
    float v = 0.0f;
    float a = 0.5f;
    float2 shift = float2(100.0f, 100.0f);
    for (int i = 0; i < 4; ++i)
    {
        v += a * Noise2D(p);
        p = p * 2.0f + shift;
        a *= 0.5f;
    }
    return v;
}

float3 ACESFilm(float3 x)
{
    float a = 2.51f;
    float b = 0.03f;
    float c = 2.43f;
    float d = 0.59f;
    float e = 0.14f;
    return saturate((x * (a * x + b)) / (x * (c * x + d) + e));
}

float3 SampleGameColor(float2 uv)
{
    int3 texCoord = int3((int)(uv.x * c_screen_size.x), (int)(uv.y * c_screen_size.y), 0);
    if (c_is_8bpp != 0)
    {
        uint palIndex = g_texGame8bpp.Load(texCoord);
        return g_texPalette.Load(int3(palIndex, 0, 0)).rgb;
    }
    else
    {
        return g_texGame.Load(texCoord).rgb;
    }
}

float RainLayer(float2 uv, float scale, float speed, float angle)
{
    float2 p = uv * scale;
    p.y += c_time * speed;
    p.x += c_time * (speed * 0.25f * c_wind_speed);
    float2 id = floor(p);
    float2 gv = frac(p) - 0.5f;
    float n = Hash21(id);
    if (n > 0.35f) return 0.0f;
    float lineX = (n - 0.2f) * 2.5f;
    float drop = smoothstep(0.04f, 0.01f, abs(gv.x - lineX));
    drop *= smoothstep(-0.5f, 0.4f, gv.y) * smoothstep(0.5f, 0.1f, gv.y);
    return drop * (0.4f + 0.6f * n);
}

float SnowLayer(float2 uv, float scale, float speed)
{
    float2 p = uv * scale;
    p.y += c_time * speed;
    p.x += sin(c_time * 1.5f + p.y * 0.5f) * 0.35f + c_time * (c_wind_speed * 0.15f);
    float2 id = floor(p);
    float2 gv = frac(p) - 0.5f;
    float n = Hash21(id);
    if (n > 0.15f) return 0.0f;
    float2 offset = float2(sin(c_time * 2.0f + n * 6.28f), cos(c_time * 1.8f + n * 6.28f)) * 0.2f;
    float flake = smoothstep(0.18f, 0.02f, length(gv - offset));
    return flake * (0.6f + 0.4f * n);
}

float4 PSMain(VSOutput input) : SV_TARGET
{
    float2 uv = input.uv;
    float3 baseColor = SampleGameColor(uv);

    float isWarmLight = (baseColor.r > 0.75f && baseColor.g > 0.55f && baseColor.b < 0.45f) ? 1.0f : 0.0f;
    float isSignalRed = (baseColor.r > 0.85f && baseColor.g < 0.2f && baseColor.b < 0.2f) ? 1.0f : 0.0f;
    float isSignalGreen = (baseColor.g > 0.85f && baseColor.r < 0.3f && baseColor.b < 0.3f) ? 1.0f : 0.0f;
    float isEmissive = saturate(isWarmLight + isSignalRed + isSignalGreen);

    float dayFactor = cos(c_time_of_day * 6.28318f) * 0.5f + 0.5f;
    float sunsetFactor = saturate(1.0f - abs(dayFactor - 0.4f) * 4.0f);

    float3 dayAmbient = float3(1.0f, 0.98f, 0.95f);
    float3 sunsetAmbient = float3(1.15f, 0.65f, 0.45f);
    float3 nightAmbient = float3(0.12f, 0.16f, 0.28f);

    float3 ambientColor = lerp(nightAmbient, dayAmbient, dayFactor);
    ambientColor = lerp(ambientColor, sunsetAmbient, sunsetFactor * 0.65f);

    float2 cloudUV = uv * 3.0f + float2(c_time * 0.015f + c_wind_speed * 0.01f, c_time * 0.008f);
    float cloudNoise = FBM(cloudUV);
    float cloudShadow = smoothstep(0.45f, 0.75f, cloudNoise) * c_cloud_density;
    float3 cloudMult = lerp(1.0f, float3(0.65f, 0.70f, 0.80f), cloudShadow * dayFactor);

    float3 litColor = baseColor * ambientColor * cloudMult;

    if (isEmissive > 0.5f)
    {
        float nightBoost = (1.0f - dayFactor) * 2.2f + 1.0f;
        litColor = lerp(litColor, baseColor * nightBoost, isEmissive);
    }

    if (c_weather_type == 1.0f || c_weather_type == 2.0f)
    {
        litColor *= (1.0f - 0.75f * c_weather_intensity);
        float rain = RainLayer(uv, 140.0f, 3.2f, 1.45f) + RainLayer(uv + 0.33f, 220.0f, 4.0f, 1.42f) * 0.7f;
        litColor += rain * float3(0.75f, 0.85f, 0.95f) * c_weather_intensity * 0.55f;
        if (c_weather_type == 2.0f && c_lightning_flash > 0.01f)
        {
            litColor += float3(1.3f, 1.4f, 1.7f) * (c_lightning_flash * 2.5f);
        }
    }
    else if (c_weather_type == 3.0f)
    {
        litColor = lerp(litColor, litColor * float3(0.85f, 0.92f, 1.05f), c_weather_intensity * 0.4f);
        float snow = SnowLayer(uv, 80.0f, 0.7f) + SnowLayer(uv + 0.41f, 140.0f, 1.1f) * 0.8f;
        litColor += float3(0.95f, 0.97f, 1.0f) * (snow * c_weather_intensity * 0.85f);
    }
    else if (c_weather_type == 4.0f)
    {
        float fog = FBM(uv * 4.0f + float2(c_time * 0.01f, 0.0f));
        float3 fogColor = lerp(float3(0.65f, 0.70f, 0.78f), sunsetAmbient * 0.8f, sunsetFactor);
        litColor = lerp(litColor, fogColor, fog * c_fog_density * 0.65f);
    }

    if (c_bloom_intensity > 0.01f && (isEmissive > 0.5f || c_lightning_flash > 0.05f))
    {
        float bloomFactor = isEmissive * (1.0f - dayFactor * 0.5f) * c_bloom_intensity;
        litColor += baseColor * (bloomFactor * 1.8f);
    }

    float3 finalColor = litColor;
    if (c_hdr_mode != 0)
    {
        return float4(finalColor, 1.0f);
    }
    else
    {
        return float4(saturate(finalColor), 1.0f);
    }
}
)";

VideoDriver_Win32DX12::VideoDriver_Win32DX12() :
		VideoDriver_Win32Base(true, false),
		driver_info(this->GetName())
{
	this->start_time = std::chrono::steady_clock::now();
	this->palette_data.resize(256, 0xFF000000);
}

VideoDriver_Win32DX12::~VideoDriver_Win32DX12()
{
	this->Stop();
}

std::optional<std::string_view> VideoDriver_Win32DX12::Start(const StringList &param)
{
	if (BlitterFactory::GetCurrentBlitter()->GetScreenDepth() == 0) return "Only real blitters supported";

	Dimension old_res = _cur_resolution;

	auto err = this->Initialize();
	if (err) {
		this->Stop();
		_cur_resolution = old_res;
		return err;
	}
	this->MakeWindow(_fullscreen);

	err = this->InitializeD3D12(param);
	if (err) {
		this->Stop();
		_cur_resolution = old_res;
		return err;
	}

	this->driver_info = GetName();
	this->driver_info += " (DirectX 12 ";
	this->driver_info += this->hdr_enabled ? "HDR scRGB" : "SDR";
	this->driver_info += ", Dynamic Weather)";

	// Direct backing store allocation on the startup thread
	if (!this->AllocateBackingStore(this->width, this->height, true)) {
		this->Stop();
		_cur_resolution = old_res;
		return "Can't allocate screen buffer for DX12";
	}
	BlitterFactory::GetCurrentBlitter()->PostResize();
	GameSizeChanged();

	MarkWholeScreenDirty();

	// Parse optional weather/time params from command line (e.g. -v win32-dx12:weather=rain,time=night)
	auto w_param = GetDriverParam(param, "weather");
	if (w_param) {
		this->auto_cycle_enabled = false;
		if (*w_param == "rain") this->current_weather_type = 1.0f;
		else if (*w_param == "storm" || *w_param == "thunderstorm") this->current_weather_type = 2.0f;
		else if (*w_param == "snow") this->current_weather_type = 3.0f;
		else if (*w_param == "fog") this->current_weather_type = 4.0f;
		else if (*w_param == "clear") this->current_weather_type = 0.0f;
	}

	auto t_param = GetDriverParam(param, "time");
	if (t_param) {
		this->auto_cycle_enabled = false;
		if (*t_param == "day" || *t_param == "noon") this->current_time_of_day = 0.0f;
		else if (*t_param == "sunset") this->current_time_of_day = 0.25f;
		else if (*t_param == "night" || *t_param == "midnight") this->current_time_of_day = 0.5f;
		else if (*t_param == "sunrise") this->current_time_of_day = 0.75f;
	}

	this->is_game_threaded = !GetDriverParamBool(param, "no_threads") && !GetDriverParamBool(param, "no_thread");

	return std::nullopt;
}

std::optional<std::string_view> VideoDriver_Win32DX12::InitializeD3D12(const StringList &param)
{
	UINT dxgi_flags = 0;
#if defined(_DEBUG)
	ComPtr<ID3D12Debug> debug_controller;
	if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug_controller)))) {
		debug_controller->EnableDebugLayer();
		dxgi_flags |= DXGI_CREATE_FACTORY_DEBUG;
	}
#endif

	if (FAILED(CreateDXGIFactory2(dxgi_flags, IID_PPV_ARGS(&this->dxgi_factory)))) {
		return "Failed to create DXGI Factory 2";
	}

	// Create D3D12 Device
	if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&this->d3d_device)))) {
		return "Failed to create D3D12 Device (Feature Level 11.0+)";
	}

	// Create Command Queue
	D3D12_COMMAND_QUEUE_DESC queue_desc = {};
	queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	queue_desc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
	if (FAILED(this->d3d_device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&this->command_queue)))) {
		return "Failed to create D3D12 Command Queue";
	}

	// Create Swap Chain
	DXGI_SWAP_CHAIN_DESC1 sc_desc = {};
	sc_desc.Width = std::max(this->width, 64);
	sc_desc.Height = std::max(this->height, 64);
	sc_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	sc_desc.SampleDesc.Count = 1;
	sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	sc_desc.BufferCount = FRAME_COUNT;
	sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	sc_desc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

	ComPtr<IDXGISwapChain1> sc1;
	if (FAILED(this->dxgi_factory->CreateSwapChainForHwnd(
			this->command_queue.Get(),
			this->main_wnd,
			&sc_desc,
			nullptr,
			nullptr,
			&sc1))) {
		return "Failed to create DXGI SwapChain";
	}
	sc1.As(&this->swapchain);

	// Disable Alt+Enter fullscreen handling by DXGI
	this->dxgi_factory->MakeWindowAssociation(this->main_wnd, DXGI_MWA_NO_ALT_ENTER);

	// Detect HDR capability only if explicitly requested, otherwise use standard high-fidelity sRGB
	// scRGB on SDR monitors causes extreme washed-out white/overexposure
	this->hdr_enabled = false;
	if (GetDriverParamBool(param, "hdr")) {
		ComPtr<IDXGIOutput> output;
		if (SUCCEEDED(this->swapchain->GetContainingOutput(&output))) {
			ComPtr<IDXGIOutput6> output6;
			if (SUCCEEDED(output.As(&output6))) {
				DXGI_OUTPUT_DESC1 desc1;
				if (SUCCEEDED(output6->GetDesc1(&desc1))) {
					if ((desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
						 desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) &&
						desc1.MaxLuminance > 300.0f) {
						this->hdr_enabled = true;
						this->hdr_peak_nits = desc1.MaxLuminance;
					}
				}
			}
		}
	}

	if (this->hdr_enabled) {
		// Switch to scRGB FP16
		this->swapchain->ResizeBuffers(FRAME_COUNT, sc_desc.Width, sc_desc.Height, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
		this->swapchain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
	}

	this->frame_index = this->swapchain->GetCurrentBackBufferIndex();

	// Create Descriptor Heaps
	D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc = {};
	rtv_heap_desc.NumDescriptors = FRAME_COUNT;
	rtv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	rtv_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
	if (FAILED(this->d3d_device->CreateDescriptorHeap(&rtv_heap_desc, IID_PPV_ARGS(&this->rtv_heap)))) {
		return "Failed to create RTV Descriptor Heap";
	}
	this->rtv_descriptor_size = this->d3d_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

	D3D12_DESCRIPTOR_HEAP_DESC srv_heap_desc = {};
	srv_heap_desc.NumDescriptors = 4; // 0=GameRGBA, 1=Palette, 2=Game8bpp, 3=Unused
	srv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	srv_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	if (FAILED(this->d3d_device->CreateDescriptorHeap(&srv_heap_desc, IID_PPV_ARGS(&this->srv_heap)))) {
		return "Failed to create SRV Descriptor Heap";
	}
	this->srv_descriptor_size = this->d3d_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

	// Create Render Target Views
	D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle = this->rtv_heap->GetCPUDescriptorHandleForHeapStart();
	for (uint32_t i = 0; i < FRAME_COUNT; ++i) {
		if (FAILED(this->swapchain->GetBuffer(i, IID_PPV_ARGS(&this->render_targets[i])))) {
			return "Failed to get SwapChain backbuffer";
		}
		this->d3d_device->CreateRenderTargetView(this->render_targets[i].Get(), nullptr, rtv_handle);
		rtv_handle.ptr += this->rtv_descriptor_size;
	}

	// Create Command Allocators & Command List
	for (uint32_t i = 0; i < FRAME_COUNT; ++i) {
		if (FAILED(this->d3d_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&this->command_allocators[i])))) {
			return "Failed to create Command Allocator";
		}
	}
	if (FAILED(this->d3d_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, this->command_allocators[0].Get(), nullptr, IID_PPV_ARGS(&this->command_list)))) {
		return "Failed to create Command List";
	}
	this->command_list->Close();

	// Create Synchronization Objects
	if (FAILED(this->d3d_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&this->fence)))) {
		return "Failed to create Fence";
	}
	this->fence_event = CreateEvent(nullptr, FALSE, FALSE, nullptr);
	if (!this->fence_event) return "Failed to create Fence Event";

	// Create Constant Buffer for Weather and Camera
	D3D12_HEAP_PROPERTIES upload_heap_props = {};
	upload_heap_props.Type = D3D12_HEAP_TYPE_UPLOAD;
	D3D12_RESOURCE_DESC cb_desc = {};
	cb_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	cb_desc.Width = sizeof(DX12WeatherConstants);
	cb_desc.Height = 1;
	cb_desc.DepthOrArraySize = 1;
	cb_desc.MipLevels = 1;
	cb_desc.Format = DXGI_FORMAT_UNKNOWN;
	cb_desc.SampleDesc.Count = 1;
	cb_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	if (FAILED(this->d3d_device->CreateCommittedResource(
			&upload_heap_props,
			D3D12_HEAP_FLAG_NONE,
			&cb_desc,
			D3D12_RESOURCE_STATE_GENERIC_READ,
			nullptr,
			IID_PPV_ARGS(&this->constant_buffer)))) {
		return "Failed to create Weather Constant Buffer";
	}
	D3D12_RANGE read_range = { 0, 0 };
	this->constant_buffer->Map(0, &read_range, &this->constant_buffer_mapped);

	if (!this->CreatePipeline()) {
		return "Failed to create D3D12 Root Signature and PSO";
	}

	return std::nullopt;
}

bool VideoDriver_Win32DX12::CreatePipeline()
{
	// 1. Root Signature
	D3D12_DESCRIPTOR_RANGE ranges[1] = {};
	ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	ranges[0].NumDescriptors = 3; // t0, t1, t2
	ranges[0].BaseShaderRegister = 0;
	ranges[0].RegisterSpace = 0;
	ranges[0].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

	D3D12_ROOT_PARAMETER root_params[2] = {};
	// Root Param 0: Descriptor Table (SRVs)
	root_params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	root_params[0].DescriptorTable.NumDescriptorRanges = 1;
	root_params[0].DescriptorTable.pDescriptorRanges = ranges;
	root_params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

	// Root Param 1: Constant Buffer (b0)
	root_params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	root_params[1].Descriptor.ShaderRegister = 0;
	root_params[1].Descriptor.RegisterSpace = 0;
	root_params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

	// Samplers (s0: Point, s1: Linear)
	D3D12_STATIC_SAMPLER_DESC samplers[2] = {};
	samplers[0].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
	samplers[0].AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	samplers[0].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	samplers[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	samplers[0].ShaderRegister = 0;
	samplers[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

	samplers[1].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	samplers[1].AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	samplers[1].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	samplers[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	samplers[1].ShaderRegister = 1;
	samplers[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

	D3D12_ROOT_SIGNATURE_DESC root_desc = {};
	root_desc.NumParameters = 2;
	root_desc.pParameters = root_params;
	root_desc.NumStaticSamplers = 2;
	root_desc.pStaticSamplers = samplers;
	root_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

	ComPtr<ID3DBlob> signature_blob;
	ComPtr<ID3DBlob> error_blob;
	if (FAILED(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature_blob, &error_blob))) {
		return false;
	}
	if (FAILED(this->d3d_device->CreateRootSignature(0, signature_blob->GetBufferPointer(), signature_blob->GetBufferSize(), IID_PPV_ARGS(&this->root_signature)))) {
		return false;
	}

	// 2. Compile Shaders
	ComPtr<ID3DBlob> vs_blob;
	ComPtr<ID3DBlob> ps_blob;
	UINT compile_flags = D3DCOMPILE_ENABLE_STRICTNESS;
#if defined(_DEBUG)
	compile_flags |= D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#else
	compile_flags |= D3DCOMPILE_OPTIMIZATION_LEVEL3;
#endif

	// Try reading precompiled dx12_vs.cso/dx12_ps.cso first, then dx12_shaders.hlsl from disk, or fallback to embedded
	HRESULT hr = D3DReadFileToBlob(L"dx12_vs.cso", &vs_blob);
	if (FAILED(hr)) {
		hr = D3DReadFileToBlob(L"build_ninja/dx12_vs.cso", &vs_blob);
	}
	if (FAILED(hr)) {
		hr = D3DCompileFromFile(L"dx12_shaders.hlsl", nullptr, nullptr, "VSMain", "vs_5_0", compile_flags, 0, &vs_blob, nullptr);
	}
	if (FAILED(hr)) {
		hr = D3DCompileFromFile(L"src/video/dx12_shaders.hlsl", nullptr, nullptr, "VSMain", "vs_5_0", compile_flags, 0, &vs_blob, nullptr);
	}
	if (FAILED(hr)) {
		hr = D3DCompile(s_embedded_hlsl, sizeof(s_embedded_hlsl), "EmbeddedVS", nullptr, nullptr, "VSMain", "vs_5_0", compile_flags, 0, &vs_blob, &error_blob);
	}
	if (FAILED(hr)) return false;

	hr = D3DReadFileToBlob(L"dx12_ps.cso", &ps_blob);
	if (FAILED(hr)) {
		hr = D3DReadFileToBlob(L"build_ninja/dx12_ps.cso", &ps_blob);
	}
	if (FAILED(hr)) {
		hr = D3DCompileFromFile(L"dx12_shaders.hlsl", nullptr, nullptr, "PSMain", "ps_5_0", compile_flags, 0, &ps_blob, nullptr);
	}
	if (FAILED(hr)) {
		hr = D3DCompileFromFile(L"src/video/dx12_shaders.hlsl", nullptr, nullptr, "PSMain", "ps_5_0", compile_flags, 0, &ps_blob, nullptr);
	}
	if (FAILED(hr)) {
		hr = D3DCompile(s_embedded_hlsl, sizeof(s_embedded_hlsl), "EmbeddedPS", nullptr, nullptr, "PSMain", "ps_5_0", compile_flags, 0, &ps_blob, &error_blob);
	}
	if (FAILED(hr)) return false;

	// 3. Create Pipeline State Objects (PSO)
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc = {};
	pso_desc.pRootSignature = this->root_signature.Get();
	pso_desc.VS = { vs_blob->GetBufferPointer(), vs_blob->GetBufferSize() };
	pso_desc.PS = { ps_blob->GetBufferPointer(), ps_blob->GetBufferSize() };

	D3D12_RASTERIZER_DESC rast_desc = {};
	rast_desc.FillMode = D3D12_FILL_MODE_SOLID;
	rast_desc.CullMode = D3D12_CULL_MODE_NONE;
	pso_desc.RasterizerState = rast_desc;

	D3D12_BLEND_DESC blend_desc = {};
	blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pso_desc.BlendState = blend_desc;
	pso_desc.DepthStencilState.DepthEnable = FALSE;
	pso_desc.DepthStencilState.StencilEnable = FALSE;
	pso_desc.SampleMask = UINT_MAX;
	pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pso_desc.NumRenderTargets = 1;
	pso_desc.SampleDesc.Count = 1;

	// SDR PSO
	pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	if (FAILED(this->d3d_device->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&this->pso_sdr)))) {
		return false;
	}

	// HDR PSO (FP16)
	pso_desc.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
	if (FAILED(this->d3d_device->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&this->pso_hdr)))) {
		return false;
	}

	return true;
}

void VideoDriver_Win32DX12::Stop()
{
	this->WaitForGpu();
	this->DestroyD3D12();
	this->VideoDriver_Win32Base::Stop();
}

void VideoDriver_Win32DX12::DestroyD3D12()
{
	if (this->constant_buffer && this->constant_buffer_mapped) {
		this->constant_buffer->Unmap(0, nullptr);
		this->constant_buffer_mapped = nullptr;
	}

	if (this->fence_event) {
		CloseHandle(this->fence_event);
		this->fence_event = nullptr;
	}

	for (uint32_t i = 0; i < FRAME_COUNT; ++i) {
		this->render_targets[i].Reset();
		this->command_allocators[i].Reset();
	}

	this->game_texture.Reset();
	this->game_upload_buffer.Reset();
	this->palette_texture.Reset();
	this->palette_upload_buffer.Reset();
	this->constant_buffer.Reset();
	this->pso_hdr.Reset();
	this->pso_sdr.Reset();
	this->root_signature.Reset();
	this->command_list.Reset();
	this->command_queue.Reset();
	this->swapchain.Reset();
	this->rtv_heap.Reset();
	this->srv_heap.Reset();
	this->fence.Reset();
	this->d3d_device.Reset();
	this->dxgi_factory.Reset();
}

void VideoDriver_Win32DX12::WaitForGpu()
{
	if (!this->command_queue || !this->fence || !this->fence_event) return;

	uint64_t current_fence = ++this->fence_value;
	this->command_queue->Signal(this->fence.Get(), current_fence);

	if (this->fence->GetCompletedValue() < current_fence) {
		this->fence->SetEventOnCompletion(current_fence, this->fence_event);
		WaitForSingleObject(this->fence_event, INFINITE);
	}
}

void VideoDriver_Win32DX12::MoveToNextFrame()
{
	if (!this->command_queue || !this->fence || !this->fence_event) return;

	uint64_t current_fence = ++this->fence_value;
	this->command_queue->Signal(this->fence.Get(), current_fence);

	this->frame_index = this->swapchain->GetCurrentBackBufferIndex();

	if (this->fence->GetCompletedValue() < current_fence) {
		this->fence->SetEventOnCompletion(current_fence, this->fence_event);
		WaitForSingleObject(this->fence_event, INFINITE);
	}
}

bool VideoDriver_Win32DX12::AllocateBackingStore(int w, int h, bool force)
{
	std::lock_guard<std::mutex> lock(this->render_mutex);

	if (!force && w == _screen.width && h == _screen.height) return false;

	this->width = w = std::max(w, 64);
	this->height = h = std::max(h, 64);

	if (!this->d3d_device || !this->swapchain) return false;

	this->WaitForGpu();

	for (uint32_t i = 0; i < FRAME_COUNT; ++i) {
		this->render_targets[i].Reset();
	}

	DXGI_FORMAT sc_format = this->hdr_enabled ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
	this->swapchain->ResizeBuffers(FRAME_COUNT, w, h, sc_format, DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
	this->frame_index = this->swapchain->GetCurrentBackBufferIndex();

	D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle = this->rtv_heap->GetCPUDescriptorHandleForHeapStart();
	for (uint32_t i = 0; i < FRAME_COUNT; ++i) {
		this->swapchain->GetBuffer(i, IID_PPV_ARGS(&this->render_targets[i]));
		this->d3d_device->CreateRenderTargetView(this->render_targets[i].Get(), nullptr, rtv_handle);
		rtv_handle.ptr += this->rtv_descriptor_size;
	}

	this->is_8bpp_mode = (BlitterFactory::GetCurrentBlitter()->GetScreenDepth() == 8);
	uint32_t bytes_per_pixel = this->is_8bpp_mode ? 1 : 4;

	// Create Game Texture
	D3D12_HEAP_PROPERTIES default_heap = {};
	default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;

	D3D12_RESOURCE_DESC tex_desc = {};
	tex_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	tex_desc.Width = w;
	tex_desc.Height = h;
	tex_desc.DepthOrArraySize = 1;
	tex_desc.MipLevels = 1;
	tex_desc.Format = this->is_8bpp_mode ? DXGI_FORMAT_R8_UINT : DXGI_FORMAT_B8G8R8A8_UNORM;
	tex_desc.SampleDesc.Count = 1;
	tex_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

	this->game_texture.Reset();
	this->d3d_device->CreateCommittedResource(
		&default_heap,
		D3D12_HEAP_FLAG_NONE,
		&tex_desc,
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
		nullptr,
		IID_PPV_ARGS(&this->game_texture));

	// Calculate 256-byte aligned pitch for upload buffer
	this->upload_pitch = (w * bytes_per_pixel + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
	size_t upload_size = this->upload_pitch * h;

	D3D12_HEAP_PROPERTIES upload_heap = {};
	upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;

	D3D12_RESOURCE_DESC buffer_desc = {};
	buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	buffer_desc.Width = upload_size;
	buffer_desc.Height = 1;
	buffer_desc.DepthOrArraySize = 1;
	buffer_desc.MipLevels = 1;
	buffer_desc.Format = DXGI_FORMAT_UNKNOWN;
	buffer_desc.SampleDesc.Count = 1;
	buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	this->game_upload_buffer.Reset();
	this->d3d_device->CreateCommittedResource(
		&upload_heap,
		D3D12_HEAP_FLAG_NONE,
		&buffer_desc,
		D3D12_RESOURCE_STATE_GENERIC_READ,
		nullptr,
		IID_PPV_ARGS(&this->game_upload_buffer));

	// Create Palette Texture (256x1, RGBA) and Upload Buffer
	D3D12_RESOURCE_DESC pal_tex_desc = {};
	pal_tex_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	pal_tex_desc.Width = 256;
	pal_tex_desc.Height = 1;
	pal_tex_desc.DepthOrArraySize = 1;
	pal_tex_desc.MipLevels = 1;
	pal_tex_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	pal_tex_desc.SampleDesc.Count = 1;

	this->palette_texture.Reset();
	this->d3d_device->CreateCommittedResource(
		&default_heap,
		D3D12_HEAP_FLAG_NONE,
		&pal_tex_desc,
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
		nullptr,
		IID_PPV_ARGS(&this->palette_texture));

	D3D12_RESOURCE_DESC pal_buf_desc = buffer_desc;
	pal_buf_desc.Width = 256 * 4;
	this->palette_upload_buffer.Reset();
	this->d3d_device->CreateCommittedResource(
		&upload_heap,
		D3D12_HEAP_FLAG_NONE,
		&pal_buf_desc,
		D3D12_RESOURCE_STATE_GENERIC_READ,
		nullptr,
		IID_PPV_ARGS(&this->palette_upload_buffer));

	// Populate SRV Descriptor Table
	D3D12_CPU_DESCRIPTOR_HANDLE srv_handle = this->srv_heap->GetCPUDescriptorHandleForHeapStart();

	// SRV 0: Game 32bpp RGBA Texture (t0)
	D3D12_SHADER_RESOURCE_VIEW_DESC srv0 = {};
	srv0.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	srv0.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv0.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv0.Texture2D.MipLevels = 1;
	this->d3d_device->CreateShaderResourceView(this->is_8bpp_mode ? nullptr : this->game_texture.Get(), &srv0, srv_handle);

	// SRV 1: Palette Texture (t1)
	srv_handle.ptr += this->srv_descriptor_size;
	D3D12_SHADER_RESOURCE_VIEW_DESC srv1 = {};
	srv1.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srv1.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv1.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv1.Texture2D.MipLevels = 1;
	this->d3d_device->CreateShaderResourceView(this->palette_texture.Get(), &srv1, srv_handle);

	// SRV 2: Game 8bpp Texture (t2)
	srv_handle.ptr += this->srv_descriptor_size;
	D3D12_SHADER_RESOURCE_VIEW_DESC srv2 = {};
	srv2.Format = DXGI_FORMAT_R8_UINT;
	srv2.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv2.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv2.Texture2D.MipLevels = 1;
	this->d3d_device->CreateShaderResourceView(this->is_8bpp_mode ? this->game_texture.Get() : nullptr, &srv2, srv_handle);

	// Allocate CPU frame memory for OpenTTD blitter
	int pitch = (w + 7) & ~7;
	this->cpu_frame_buffer.resize(pitch * h * bytes_per_pixel, 0);

	_screen.dst_ptr = this->cpu_frame_buffer.data();
	_screen.pitch = pitch;
	_screen.width = w;
	_screen.height = h;

	BlitterFactory::GetCurrentBlitter()->PostResize();

	return true;
}

void *VideoDriver_Win32DX12::GetVideoPointer()
{
	return this->cpu_frame_buffer.data();
}

void VideoDriver_Win32DX12::ReleaseVideoPointer()
{
}

void VideoDriver_Win32DX12::UpdateWeatherAndLighting(float delta_time)
{
	// День/ночь полностью вырезаны: всегда стабильный чистый дневной свет (c_time_of_day = 0.0f)
	this->current_time_of_day = 0.0f;

	// Спокойная смена погоды раз в несколько минут без стробоскопа
	this->weather_timer += delta_time;
	if (this->weather_timer >= 180.0f) {
		this->weather_timer = 0.0f;
		this->current_weather_type = fmodf(this->current_weather_type + 1.0f, 5.0f);
	}

	this->lightning_intensity = 0.0f;
}

void VideoDriver_Win32DX12::Paint()
{
	PerformanceMeasurer framerate(PerformanceElement::Video);

	std::lock_guard<std::mutex> lock(this->render_mutex);

	if (!this->game_upload_buffer || !this->swapchain) return;

	auto now = std::chrono::steady_clock::now();
	float elapsed = std::chrono::duration<float>(now - this->start_time).count();
	static auto last_frame_time = now;
	float dt = std::chrono::duration<float>(now - last_frame_time).count();
	last_frame_time = now;
	if (dt > 0.1f) dt = 0.016f;

	this->UpdateWeatherAndLighting(dt);

	uint32_t bytes_per_pixel = this->is_8bpp_mode ? 1 : 4;
	uint32_t width_bytes = this->width * bytes_per_pixel;
	uint32_t src_pitch_bytes = _screen.pitch * bytes_per_pixel;

	size_t needed_bytes = (size_t)this->height * src_pitch_bytes;
	if (this->cpu_frame_buffer.size() < needed_bytes) {
		this->cpu_frame_buffer.resize(needed_bytes, 0);
	}

	// 1. Copy changed CPU lines to GPU Upload Buffer
	int dirty_top = 0;
	int dirty_bottom = this->height;
	int dirty_left = 0;
	int dirty_right = this->width;
	bool has_dirty_rect = false;

	if (!IsEmptyRect(this->dirty_rect)) {
		dirty_top = std::max(0, this->dirty_rect.top);
		dirty_bottom = std::min(this->height, this->dirty_rect.bottom);
		dirty_left = std::max(0, this->dirty_rect.left);
		dirty_right = std::min(this->width, this->dirty_rect.right);
		has_dirty_rect = (dirty_top < dirty_bottom && dirty_left < dirty_right);
	}

	void *upload_ptr = nullptr;
	D3D12_RANGE read_range = { 0, 0 };
	if (SUCCEEDED(this->game_upload_buffer->Map(0, &read_range, &upload_ptr))) {
		uint8_t *src = this->cpu_frame_buffer.data();
		uint8_t *dst = static_cast<uint8_t *>(upload_ptr);

		if (has_dirty_rect) {
			size_t copy_bytes = static_cast<size_t>(dirty_right - dirty_left) * bytes_per_pixel;
			size_t x_offset = static_cast<size_t>(dirty_left) * bytes_per_pixel;
			for (int y = dirty_top; y < dirty_bottom; ++y) {
				memcpy(dst + y * this->upload_pitch + x_offset, src + y * src_pitch_bytes + x_offset, copy_bytes);
			}
		} else {
			for (int y = 0; y < this->height; ++y) {
				memcpy(dst + y * this->upload_pitch, src + y * src_pitch_bytes, width_bytes);
			}
		}
		this->game_upload_buffer->Unmap(0, nullptr);
	}
	this->dirty_rect = {};

	// 2. Update palette if dirty
	bool update_palette = CopyPalette(this->local_palette);
	if (update_palette) {
		for (uint i = 0; i < 256; ++i) {
			this->palette_data[i] = ((uint32_t)this->local_palette.palette[i].r) |
									(((uint32_t)this->local_palette.palette[i].g) << 8) |
									(((uint32_t)this->local_palette.palette[i].b) << 16) |
									(0xFF000000);
		}
		void *pal_upload = nullptr;
		if (SUCCEEDED(this->palette_upload_buffer->Map(0, &read_range, &pal_upload))) {
			memcpy(pal_upload, this->palette_data.data(), 256 * 4);
			this->palette_upload_buffer->Unmap(0, nullptr);
		}
	}

	// 3. Fill Weather & Atmosphere Constants
	if (this->constant_buffer_mapped) {
		DX12WeatherConstants *cb = static_cast<DX12WeatherConstants *>(this->constant_buffer_mapped);
		cb->time = elapsed;
		cb->time_of_day = 0.0f; // Всегда чистый день, без стробоскопа
		cb->weather_type = this->current_weather_type;
		cb->weather_intensity = 0.85f;
		cb->wind_speed = 1.0f;
		cb->lightning_flash = 0.0f;
		cb->screen_size[0] = static_cast<float>(this->width);
		cb->screen_size[1] = static_cast<float>(this->height);
		cb->hdr_mode = this->hdr_enabled ? 1 : 0;
		cb->is_8bpp = this->is_8bpp_mode ? 1 : 0;
		cb->hdr_peak_nits = this->hdr_peak_nits;
		cb->bloom_intensity = 0.0f;
		cb->cloud_density = 0.35f;
		cb->fog_density = 0.25f;

		// Расчет сезонов по внутриигровому календарю:
		// Зима: декабрь(11), январь(0), февраль(1)
		// Осень: сентябрь(8), октябрь(9), ноябрь(10)
		int m = static_cast<int>(TimerGameCalendar::month);
		float target_snow = (m == 11 || m == 0 || m == 1) ? 1.0f : 0.0f;
		float target_autumn = (m == 8 || m == 9 || m == 10) ? 1.0f : 0.0f;

		// Плавный интерполяционный переход (10-15 секунд) без резких скачков
		static float s_cur_snow = 0.0f;
		static float s_cur_autumn = 0.0f;
		s_cur_snow += (target_snow - s_cur_snow) * std::clamp(dt * 0.15f, 0.0f, 1.0f);
		s_cur_autumn += (target_autumn - s_cur_autumn) * std::clamp(dt * 0.15f, 0.0f, 1.0f);

		cb->season_autumn = s_cur_autumn;
		cb->season_snow = s_cur_snow;
		cb->heat_haze_intensity = 1.0f;
		cb->unused_pad = 0.0f;
	}

	// 4. Record D3D12 Commands
	auto &allocator = this->command_allocators[this->frame_index];
	allocator->Reset();
	this->command_list->Reset(allocator.Get(), this->hdr_enabled ? this->pso_hdr.Get() : this->pso_sdr.Get());

	// Copy Upload Buffer to Texture
	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = this->game_texture.Get();
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	this->command_list->ResourceBarrier(1, &barrier);

	D3D12_TEXTURE_COPY_LOCATION dst_loc = {};
	dst_loc.pResource = this->game_texture.Get();
	dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	dst_loc.SubresourceIndex = 0;

	D3D12_TEXTURE_COPY_LOCATION src_loc = {};
	src_loc.pResource = this->game_upload_buffer.Get();
	src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	src_loc.PlacedFootprint.Offset = 0;
	src_loc.PlacedFootprint.Footprint.Format = this->is_8bpp_mode ? DXGI_FORMAT_R8_UINT : DXGI_FORMAT_B8G8R8A8_UNORM;
	src_loc.PlacedFootprint.Footprint.Width = this->width;
	src_loc.PlacedFootprint.Footprint.Height = this->height;
	src_loc.PlacedFootprint.Footprint.Depth = 1;
	src_loc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(this->upload_pitch);

	if (has_dirty_rect) {
		D3D12_BOX box = {};
		box.left = static_cast<UINT>(dirty_left);
		box.top = static_cast<UINT>(dirty_top);
		box.front = 0;
		box.right = static_cast<UINT>(dirty_right);
		box.bottom = static_cast<UINT>(dirty_bottom);
		box.back = 1;
		this->command_list->CopyTextureRegion(&dst_loc, dirty_left, dirty_top, 0, &src_loc, &box);
	} else {
		this->command_list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
	}

	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	this->command_list->ResourceBarrier(1, &barrier);

	// Copy Palette if updated
	if (update_palette) {
		barrier.Transition.pResource = this->palette_texture.Get();
		barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
		barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
		this->command_list->ResourceBarrier(1, &barrier);

		D3D12_TEXTURE_COPY_LOCATION pal_dst = {};
		pal_dst.pResource = this->palette_texture.Get();
		pal_dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		pal_dst.SubresourceIndex = 0;

		D3D12_TEXTURE_COPY_LOCATION pal_src = {};
		pal_src.pResource = this->palette_upload_buffer.Get();
		pal_src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		pal_src.PlacedFootprint.Offset = 0;
		pal_src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		pal_src.PlacedFootprint.Footprint.Width = 256;
		pal_src.PlacedFootprint.Footprint.Height = 1;
		pal_src.PlacedFootprint.Footprint.Depth = 1;
		pal_src.PlacedFootprint.Footprint.RowPitch = 256 * 4;

		this->command_list->CopyTextureRegion(&pal_dst, 0, 0, 0, &pal_src, nullptr);

		barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
		barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
		this->command_list->ResourceBarrier(1, &barrier);
	}

	// Prepare Back Buffer for Rendering
	barrier.Transition.pResource = this->render_targets[this->frame_index].Get();
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
	this->command_list->ResourceBarrier(1, &barrier);

	D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle = this->rtv_heap->GetCPUDescriptorHandleForHeapStart();
	rtv_handle.ptr += this->frame_index * this->rtv_descriptor_size;

	D3D12_VIEWPORT viewport = { 0.0f, 0.0f, static_cast<float>(this->width), static_cast<float>(this->height), 0.0f, 1.0f };
	D3D12_RECT scissor = { 0, 0, this->width, this->height };

	this->command_list->RSSetViewports(1, &viewport);
	this->command_list->RSSetScissorRects(1, &scissor);
	this->command_list->OMSetRenderTargets(1, &rtv_handle, FALSE, nullptr);

	this->command_list->SetGraphicsRootSignature(this->root_signature.Get());
	ID3D12DescriptorHeap *heaps[] = { this->srv_heap.Get() };
	this->command_list->SetDescriptorHeaps(1, heaps);
	this->command_list->SetGraphicsRootDescriptorTable(0, this->srv_heap->GetGPUDescriptorHandleForHeapStart());
	this->command_list->SetGraphicsRootConstantBufferView(1, this->constant_buffer->GetGPUVirtualAddress());

	// Draw Fullscreen Triangle with HDR & Weather
	this->command_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	this->command_list->DrawInstanced(3, 1, 0, 0);

	// Transition Back Buffer to PRESENT
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
	this->command_list->ResourceBarrier(1, &barrier);

	this->command_list->Close();

	// 5. Execute Command List
	ID3D12CommandList *lists[] = { this->command_list.Get() };
	this->command_queue->ExecuteCommandLists(1, lists);

	// 6. Present
	UINT sync_interval = this->vsync_enabled ? 1 : 0;
	UINT present_flags = (this->vsync_enabled || this->fullscreen) ? 0 : DXGI_PRESENT_ALLOW_TEARING;
	this->swapchain->Present(sync_interval, present_flags);

	this->MoveToNextFrame();
}

bool VideoDriver_Win32DX12::ToggleFullscreen(bool full_screen)
{
	this->fullscreen = full_screen;
	_fullscreen = full_screen;

	if (this->main_wnd == nullptr) return false;

	if (full_screen) {
		GetWindowRect(this->main_wnd, &this->windowed_rect);
		this->windowed_style = GetWindowLong(this->main_wnd, GWL_STYLE);

		HMONITOR hMon = MonitorFromWindow(this->main_wnd, MONITOR_DEFAULTTONEAREST);
		MONITORINFO mi = { sizeof(mi) };
		GetMonitorInfo(hMon, &mi);

		SetWindowLongPtr(this->main_wnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
		SetWindowPos(this->main_wnd, HWND_TOP,
			mi.rcMonitor.left, mi.rcMonitor.top,
			mi.rcMonitor.right - mi.rcMonitor.left,
			mi.rcMonitor.bottom - mi.rcMonitor.top,
			SWP_FRAMECHANGED | SWP_SHOWWINDOW);

		int w = mi.rcMonitor.right - mi.rcMonitor.left;
		int h = mi.rcMonitor.bottom - mi.rcMonitor.top;
		this->ClientSizeChanged(w, h, true);
	} else {
		DWORD style = (this->windowed_style != 0) ? this->windowed_style : (WS_OVERLAPPEDWINDOW | WS_VISIBLE);
		SetWindowLongPtr(this->main_wnd, GWL_STYLE, style);

		int w = (this->windowed_rect.right > this->windowed_rect.left) ? (this->windowed_rect.right - this->windowed_rect.left) : (this->width_org > 0 ? this->width_org : 1280);
		int h = (this->windowed_rect.bottom > this->windowed_rect.top) ? (this->windowed_rect.bottom - this->windowed_rect.top) : (this->height_org > 0 ? this->height_org : 720);

		SetWindowPos(this->main_wnd, HWND_NOTOPMOST,
			this->windowed_rect.left, this->windowed_rect.top,
			w, h,
			SWP_FRAMECHANGED | SWP_SHOWWINDOW);

		RECT cr;
		GetClientRect(this->main_wnd, &cr);
		this->ClientSizeChanged(cr.right - cr.left, cr.bottom - cr.top, true);
	}

	InvalidateWindowClassesData(WindowClass::GameOptions, 3);
	return true;
}

bool VideoDriver_Win32DX12::ChangeResolution(int w, int h)
{
	this->width_org = w;
	this->height_org = h;

	if (this->fullscreen) {
		return this->ToggleFullscreen(true);
	}

	RECT r;
	SetRect(&r, 0, 0, w, h);
	AdjustWindowRect(&r, GetWindowLong(this->main_wnd, GWL_STYLE), FALSE);

	SetWindowPos(this->main_wnd, 0, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOZORDER | SWP_NOMOVE);
	this->ClientSizeChanged(w, h, true);
	return true;
}

bool VideoDriver_Win32DX12::AfterBlitterChange()
{
	return this->AllocateBackingStore(this->width, this->height, true);
}

void VideoDriver_Win32DX12::ToggleVsync(bool vsync)
{
	this->vsync_enabled = vsync;
}
