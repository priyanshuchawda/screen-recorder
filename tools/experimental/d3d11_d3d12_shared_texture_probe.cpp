#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <iostream>

#include "encoder/encoder_probe.h"

using Microsoft::WRL::ComPtr;

int wmain() {
    sr::ProbeResult hardware{};
    if (!sr::EncoderProbe::run(hardware) || !hardware.d3d_device) {
        std::wcerr << L"event=interop_probe_failed stage=d3d11_device" << std::endl;
        return 2;
    }
    ComPtr<IDXGIDevice> dxgi_device;
    ComPtr<IDXGIAdapter> adapter;
    HRESULT hr = hardware.d3d_device.As(&dxgi_device);
    if (SUCCEEDED(hr)) hr = dxgi_device->GetAdapter(&adapter);
    if (FAILED(hr) || !adapter) {
        std::wcerr << L"event=interop_probe_failed stage=adapter hr=0x" << std::hex
                   << static_cast<unsigned>(hr) << std::endl;
        return 3;
    }
    ComPtr<ID3D12Device> d3d12_device;
    hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
                           IID_PPV_ARGS(&d3d12_device));
    if (FAILED(hr) || !d3d12_device) {
        std::wcout << L"event=interop_unavailable stage=d3d12_device hr=0x" << std::hex
                   << static_cast<unsigned>(hr) << std::endl;
        return 0;
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 1920;
    desc.Height = 1080;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    ComPtr<ID3D11Texture2D> shared_texture;
    hr = hardware.d3d_device->CreateTexture2D(&desc, nullptr, &shared_texture);
    if (FAILED(hr) || !shared_texture) {
        std::wcout << L"event=interop_nv12_create_failed hr=0x" << std::hex
                   << static_cast<unsigned>(hr)
                   << L"; current production NV12 surfaces are unshared" << std::endl;
        return 0;
    }
    ComPtr<IDXGIResource1> resource;
    hr = shared_texture.As(&resource);
    if (FAILED(hr) || !resource) {
        std::wcout << L"event=interop_nv12_resource_interface_failed hr=0x" << std::hex
                   << static_cast<unsigned>(hr) << std::endl;
        return 0;
    }
    HANDLE shared_handle = nullptr;
    hr = resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                      nullptr, &shared_handle);
    if (FAILED(hr) || !shared_handle) {
        std::wcout << L"event=interop_nv12_handle_failed hr=0x" << std::hex
                   << static_cast<unsigned>(hr) << std::endl;
        return 0;
    }
    ComPtr<ID3D12Resource> imported;
    hr = d3d12_device->OpenSharedHandle(shared_handle, IID_PPV_ARGS(&imported));
    CloseHandle(shared_handle);
    if (FAILED(hr) || !imported) {
        std::wcout << L"event=interop_nv12_open_failed hr=0x" << std::hex
                   << static_cast<unsigned>(hr)
                   << L"; no readback or fallback copy was attempted" << std::endl;
        return 0;
    }
    const D3D12_RESOURCE_DESC imported_desc = imported->GetDesc();
    std::wcout << L"event=interop_nv12_shared_resource adapter=" << hardware.adapter_name
               << L" created_width=" << desc.Width << L" created_height=" << desc.Height
               << L" imported_width=" << imported_desc.Width
               << L" imported_height=" << imported_desc.Height
               << L" imported_format=" << static_cast<unsigned>(imported_desc.Format)
               << L" imported_dimension=" << static_cast<unsigned>(imported_desc.Dimension)
               << L" sample_count=" << imported_desc.SampleDesc.Count
               << L" data_copy_performed=0 synchronization_tested=0" << std::endl;

    ComPtr<ID3D11Device5> device5;
    const HRESULT device5_hr = hardware.d3d_device.As(&device5);
    ComPtr<ID3D11DeviceContext4> context4;
    const HRESULT context4_hr = hardware.d3d_context.As(&context4);
    std::wcout << L"event=interop_fence_interfaces device5_hr=0x" << std::hex
               << static_cast<unsigned>(device5_hr) << L" context4_hr=0x"
               << static_cast<unsigned>(context4_hr)
               << L"" << std::endl;
    if (FAILED(device5_hr) || FAILED(context4_hr)) return 0;

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    hr = d3d12_device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue));
    if (FAILED(hr) || !queue) {
        std::wcout << L"event=interop_fence_failed stage=d3d12_queue hr=0x" << std::hex
                   << static_cast<unsigned>(hr) << std::endl;
        return 0;
    }
    ComPtr<ID3D12Fence> fence12;
    hr = d3d12_device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence12));
    if (FAILED(hr) || !fence12) {
        std::wcout << L"event=interop_fence_failed stage=d3d12_create hr=0x" << std::hex
                   << static_cast<unsigned>(hr) << std::endl;
        return 0;
    }
    HANDLE fence_handle = nullptr;
    hr = d3d12_device->CreateSharedHandle(fence12.Get(), nullptr, GENERIC_ALL, nullptr,
                                          &fence_handle);
    if (FAILED(hr) || !fence_handle) {
        std::wcout << L"event=interop_fence_failed stage=create_shared_handle hr=0x" << std::hex
                   << static_cast<unsigned>(hr) << std::endl;
        return 0;
    }
    ComPtr<ID3D11Fence> fence11;
    hr = device5->OpenSharedFence(fence_handle, IID_PPV_ARGS(&fence11));
    CloseHandle(fence_handle);
    if (FAILED(hr) || !fence11) {
        std::wcout << L"event=interop_fence_failed stage=d3d11_open_shared hr=0x" << std::hex
                   << static_cast<unsigned>(hr) << std::endl;
        return 0;
    }
    hr = context4->Signal(fence11.Get(), 1);
    if (FAILED(hr)) {
        std::wcout << L"event=interop_fence_failed stage=d3d11_signal hr=0x" << std::hex
                   << static_cast<unsigned>(hr) << std::endl;
        return 0;
    }
    hr = queue->Wait(fence12.Get(), 1);
    if (SUCCEEDED(hr)) hr = queue->Signal(fence12.Get(), 2);
    if (FAILED(hr)) {
        std::wcout << L"event=interop_fence_failed stage=d3d12_wait_or_signal hr=0x" << std::hex
                   << static_cast<unsigned>(hr) << std::endl;
        return 0;
    }
    HANDLE completed_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!completed_event) {
        std::wcout << L"event=interop_fence_failed stage=create_event win32_error="
                   << GetLastError() << std::endl;
        return 0;
    }
    hr = fence12->SetEventOnCompletion(2, completed_event);
    const DWORD wait_result = SUCCEEDED(hr) ? WaitForSingleObject(completed_event, 2000) : WAIT_FAILED;
    CloseHandle(completed_event);
    std::wcout << L"event=interop_shared_fence d3d11_signal_hr=0x" << std::hex
               << static_cast<unsigned>(hr) << L" d3d12_queue_completion="
               << (wait_result == WAIT_OBJECT_0 ? L"ok" : L"timeout_or_failed")
               << L" fence_value=" << std::dec << fence12->GetCompletedValue() << std::endl;
    return 0;
}
