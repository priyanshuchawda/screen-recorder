#pragma once

#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <wrl/client.h>

#include <cstddef>
#include <vector>

namespace sr {

inline bool extract_h264_sequence_header_from_annex_b(
    const BYTE* data, size_t size, std::vector<BYTE>& header) {
    header.clear();
    if (!data || size < 4) return false;

    try {

    struct StartCode { size_t offset; size_t length; };
    std::vector<StartCode> starts;
    for (size_t i = 0; i + 3 <= size;) {
        if (i + 4 <= size && data[i] == 0 && data[i + 1] == 0 &&
            data[i + 2] == 0 && data[i + 3] == 1) {
            starts.push_back({i, 4});
            i += 4;
        } else if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            starts.push_back({i, 3});
            i += 3;
        } else {
            ++i;
        }
    }

    bool found_sps = false;
    bool found_pps = false;
    for (size_t i = 0; i < starts.size(); ++i) {
        const size_t nal = starts[i].offset + starts[i].length;
        const size_t end = i + 1 < starts.size() ? starts[i + 1].offset : size;
        if (nal >= end) continue;
        const BYTE type = data[nal] & 0x1f;
        if (type != 7 && type != 8) continue;
        header.insert(header.end(), data + starts[i].offset, data + end);
        found_sps = found_sps || type == 7;
        found_pps = found_pps || type == 8;
    }
    if (!found_sps || !found_pps) header.clear();
    return found_sps && found_pps;
    } catch (...) {
        header.clear();
        return false;
    }
}

inline HRESULT extract_h264_sequence_header_from_sample(
    IMFSample* sample, std::vector<BYTE>& header) {
    if (!sample) return E_POINTER;
    Microsoft::WRL::ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = sample->ConvertToContiguousBuffer(&buffer);
    if (FAILED(hr)) return hr;

    BYTE* data = nullptr;
    DWORD maximum_length = 0;
    DWORD current_length = 0;
    hr = buffer->Lock(&data, &maximum_length, &current_length);
    if (FAILED(hr)) return hr;
    const bool extracted = extract_h264_sequence_header_from_annex_b(
        data, current_length, header);
    const HRESULT unlock_hr = buffer->Unlock();
    if (FAILED(unlock_hr)) return unlock_hr;
    return extracted ? S_OK : MF_E_INVALIDMEDIATYPE;
}

} // namespace sr
