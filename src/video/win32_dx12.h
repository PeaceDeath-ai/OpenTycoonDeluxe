/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file win32_dx12.h DirectX 12 HDR Video Driver with Dynamic Weather for OpenTTD. */

#ifndef VIDEO_WIN32_DX12_H
#define VIDEO_WIN32_DX12_H

#include "win32_v.h"
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <vector>
#include <string>
#include <chrono>
#include <mutex>
#include <atomic>

using Microsoft::WRL::ComPtr;

/** DirectX 12 Weather & HDR constant buffer matching dx12_shaders.hlsl */
struct alignas(256) DX12WeatherConstants {
	float time = 0.0f;              ///< Time in seconds
	float time_of_day = 0.0f;       ///< 0.0=Noon, 0.25=Sunset, 0.5=Night, 0.75=Sunrise
	float weather_type = 0.0f;      ///< 0=Clear, 1=Rain, 2=Thunderstorm, 3=Snow, 4=Fog
	float weather_intensity = 0.0f; ///< 0.0 to 1.0
	float wind_speed = 1.0f;        ///< Wind direction & speed
	float lightning_flash = 0.0f;   ///< Flash brightness (0.0 to 1.0)
	float screen_size[2] = { 0.0f, 0.0f }; ///< Screen dimensions (w, h)
	uint32_t hdr_mode = 0;          ///< 1=scRGB HDR, 0=SDR
	uint32_t is_8bpp = 0;           ///< 1=8bpp Paletted, 0=32bpp RGBA
	float hdr_peak_nits = 1000.0f;  ///< Display peak luminance
	float bloom_intensity = 0.85f;  ///< Glow strength for night lights
	float cloud_density = 0.65f;    ///< Moving cloud shadows
	float fog_density = 0.40f;      ///< Fog thickness
	float camera_offset[2] = { 0.0f, 0.0f }; ///< Viewport pan offset
	float season_autumn = 0.0f;     ///< 0.0 to 1.0 (Autumn foliage)
	float season_snow = 0.0f;       ///< 0.0 to 1.0 (Winter snow cover)
	float heat_haze_intensity = 1.0f; ///< Heat haze strength
	float unused_pad = 0.0f;
	uint32_t _padding[12] = {};     ///< Align to 256 bytes
};

/** DirectX 12 Video Driver with HDR and Dynamic Weather. */
class VideoDriver_Win32DX12 : public VideoDriver_Win32Base {
public:
	VideoDriver_Win32DX12();
	~VideoDriver_Win32DX12() override;

	std::optional<std::string_view> Start(const StringList &param) override;
	void Stop() override;

	bool ToggleFullscreen(bool fullscreen) override;
	bool ChangeResolution(int w, int h) override;
	bool AfterBlitterChange() override;
	bool HasEfficient8Bpp() const override { return true; }
	void ToggleVsync(bool vsync) override;

	std::string_view GetName() const override { return "win32-dx12"; }
	std::string_view GetInfoString() const override { return this->driver_info; }

	bool LockVideoBuffer() override { _screen.dst_ptr = this->cpu_frame_buffer.data(); return true; }
	void UnlockVideoBuffer() override {}

protected:
	void Paint() override;
	bool AllocateBackingStore(int w, int h, bool force = false) override;
	void *GetVideoPointer() override;
	void ReleaseVideoPointer() override;
	void PaletteChanged(HWND) override {}

private:
	static constexpr uint32_t FRAME_COUNT = 2;

	std::string driver_info;
	bool vsync_enabled = true;
	bool hdr_enabled = false;
	float hdr_peak_nits = 1000.0f;

	// D3D12 Core Objects
	ComPtr<IDXGIFactory4> dxgi_factory;
	ComPtr<ID3D12Device> d3d_device;
	ComPtr<ID3D12CommandQueue> command_queue;
	ComPtr<IDXGISwapChain3> swapchain;
	ComPtr<ID3D12CommandAllocator> command_allocators[FRAME_COUNT];
	ComPtr<ID3D12GraphicsCommandList> command_list;
	ComPtr<ID3D12Fence> fence;
	uint64_t fence_value = 0;
	HANDLE fence_event = nullptr;
	uint32_t frame_index = 0;

	// Descriptors
	ComPtr<ID3D12DescriptorHeap> rtv_heap;
	ComPtr<ID3D12DescriptorHeap> srv_heap;
	uint32_t rtv_descriptor_size = 0;
	uint32_t srv_descriptor_size = 0;
	ComPtr<ID3D12Resource> render_targets[FRAME_COUNT];

	// Pipeline state
	ComPtr<ID3D12RootSignature> root_signature;
	ComPtr<ID3D12PipelineState> pso_hdr;
	ComPtr<ID3D12PipelineState> pso_sdr;

	// Textures and Upload Buffers
	ComPtr<ID3D12Resource> game_texture;
	ComPtr<ID3D12Resource> game_upload_buffer;
	ComPtr<ID3D12Resource> palette_texture;
	ComPtr<ID3D12Resource> palette_upload_buffer;
	ComPtr<ID3D12Resource> constant_buffer;
	void *constant_buffer_mapped = nullptr;

	// CPU-side frame memory for OpenTTD blitter
	std::vector<uint8_t> cpu_frame_buffer;
	std::vector<uint32_t> palette_data;
	Palette local_palette = {};
	bool is_8bpp_mode = false;
	size_t upload_pitch = 0;
	std::mutex render_mutex;
	RECT windowed_rect = {};
	DWORD windowed_style = 0;

	// Weather and Time State
	std::chrono::steady_clock::time_point start_time;
	float current_weather_type = 0.0f; // 0=Clear, 1=Rain, 2=Thunderstorm, 3=Snow, 4=Fog
	float weather_timer = 0.0f;
	float lightning_timer = 0.0f;
	float lightning_intensity = 0.0f;
	float current_time_of_day = 0.0f; // 0.0..1.0
	bool auto_cycle_enabled = true;

	std::optional<std::string_view> InitializeD3D12(const StringList &param);
	void DestroyD3D12();
	bool CreatePipeline();
	void UpdateWeatherAndLighting(float delta_time);
	void WaitForGpu();
	void MoveToNextFrame();
};

/** Factory for DirectX 12 Video Driver. */
class FVideoDriver_Win32DX12 : public DriverFactoryBase {
public:
	FVideoDriver_Win32DX12() : DriverFactoryBase(Driver::Type::Video, 12, "win32-dx12", "Win32 DirectX 12 HDR Video Driver") {}
	std::unique_ptr<Driver> CreateInstance() const override { return std::make_unique<VideoDriver_Win32DX12>(); }

protected:
	bool UsesHardwareAcceleration() const override { return true; }
};

#endif /* VIDEO_WIN32_DX12_H */
