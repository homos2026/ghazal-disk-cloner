#ifdef _WIN32
#include "win32/win_common.h"
#include "win32/vss_snapshot.h"

#include <objbase.h>
#include <vss.h>
#include <vswriter.h>
#include <vsbackup.h>
#include <algorithm>
#include <cstdio>

namespace ghazal {
namespace {

std::wstring normalize_vol_root(std::wstring s) {
    if (s.empty()) return s;
    if (s.back() != L'\\') s.push_back(L'\\');
    return s;
}

HRESULT wait_vss_async(IVssAsync* async_op) {
    if (!async_op) return E_POINTER;
    HRESULT hr = async_op->Wait();
    if (FAILED(hr)) return hr;
    HRESULT status = S_OK;
    hr = async_op->QueryStatus(&status, nullptr);
    if (FAILED(hr)) return hr;
    if (status == VSS_S_ASYNC_CANCELLED) return E_ABORT;
    return S_OK;
}

std::string hex_hr(const char* step, HRESULT hr) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%s failed (HRESULT 0x%08lX)", step, static_cast<unsigned long>(hr));
    return buf;
}

}  // namespace

struct VssSnapshotSet::Impl {
    IVssBackupComponents* comp = nullptr;
    VSS_ID set_id{};
    bool created = false;
    bool com_inited = false;
    std::map<std::wstring, std::wstring> root_to_device;
};

VssSnapshotSet::~VssSnapshotSet() {
    release();
}

void VssSnapshotSet::release() {
    if (!impl_) return;
    if (impl_->comp) {
        if (impl_->created) {
            LONG deleted = 0;
            VSS_ID non_deleted{};
            impl_->comp->DeleteSnapshots(impl_->set_id, VSS_OBJECT_SNAPSHOT_SET, TRUE, &deleted, &non_deleted);
            impl_->created = false;
        }
        impl_->comp->Release();
        impl_->comp = nullptr;
    }
    if (impl_->com_inited) {
        CoUninitialize();
        impl_->com_inited = false;
    }
    delete impl_;
    impl_ = nullptr;
}

std::wstring VssSnapshotSet::snapshot_device_for(const std::wstring& volume_root) const {
    if (!impl_) return {};
    auto key = normalize_vol_root(volume_root);
    auto it = impl_->root_to_device.find(key);
    if (it != impl_->root_to_device.end()) return it->second;
    return {};
}

bool VssSnapshotSet::create(const std::vector<std::wstring>& volume_roots, std::string& err_out) {
    release();
    if (volume_roots.empty()) {
        err_out = "No volumes specified for VSS.";
        return false;
    }
    if (is_running_in_winpe()) {
        err_out = "Running inside WinPE; using offline direct volume access.";
        return false;
    }
    HMODULE hvss = LoadLibraryW(L"vssapi.dll");
    if (!hvss) {
        err_out = "vssapi.dll unavailable on this system.";
        return false;
    }

    impl_ = new Impl();
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (hr == S_OK || hr == S_FALSE) {
        impl_->com_inited = true;
    } else if (hr != RPC_E_CHANGED_MODE) {
        err_out = hex_hr("CoInitializeEx", hr);
        release();
        return false;
    }

    CoInitializeSecurity(nullptr, -1, nullptr, nullptr,
                         RPC_C_AUTHN_LEVEL_PKT_PRIVACY,
                         RPC_C_IMP_LEVEL_IDENTIFY, nullptr, EOAC_NONE, nullptr);

    hr = CreateVssBackupComponents(&impl_->comp);
    if (FAILED(hr) || !impl_->comp) {
        err_out = hex_hr("CreateVssBackupComponents", hr);
        release();
        return false;
    }

    hr = impl_->comp->InitializeForBackup();
    if (FAILED(hr)) {
        err_out = hex_hr("InitializeForBackup", hr);
        release();
        return false;
    }

    hr = impl_->comp->SetContext(VSS_CTX_BACKUP);
    if (FAILED(hr)) {
        err_out = hex_hr("SetContext(VSS_CTX_BACKUP)", hr);
        release();
        return false;
    }

    hr = impl_->comp->SetBackupState(false, false, VSS_BT_COPY, false);
    if (FAILED(hr)) {
        err_out = hex_hr("SetBackupState", hr);
        release();
        return false;
    }

    {
        IVssAsync* async_meta = nullptr;
        hr = impl_->comp->GatherWriterMetadata(&async_meta);
        if (SUCCEEDED(hr) && async_meta) {
            wait_vss_async(async_meta);
            async_meta->Release();
        }
    }

    hr = impl_->comp->StartSnapshotSet(&impl_->set_id);
    if (FAILED(hr)) {
        err_out = hex_hr("StartSnapshotSet", hr);
        release();
        return false;
    }

    std::vector<std::pair<std::wstring, VSS_ID>> added;
    for (const auto& r : volume_roots) {
        std::wstring root = normalize_vol_root(r);
        VSS_ID snap_id{};
        hr = impl_->comp->AddToSnapshotSet(const_cast<LPWSTR>(root.c_str()), GUID_NULL, &snap_id);
        if (FAILED(hr)) {
            err_out = hex_hr("AddToSnapshotSet", hr);
            release();
            return false;
        }
        added.emplace_back(std::move(root), snap_id);
    }

    {
        IVssAsync* async_prep = nullptr;
        hr = impl_->comp->PrepareForBackup(&async_prep);
        if (FAILED(hr)) {
            err_out = hex_hr("PrepareForBackup", hr);
            release();
            return false;
        }
        if (async_prep) {
            hr = wait_vss_async(async_prep);
            async_prep->Release();
            if (FAILED(hr)) {
                err_out = hex_hr("PrepareForBackup::Wait", hr);
                release();
                return false;
            }
        }
    }

    {
        IVssAsync* async_do = nullptr;
        hr = impl_->comp->DoSnapshotSet(&async_do);
        if (FAILED(hr)) {
            err_out = hex_hr("DoSnapshotSet", hr);
            release();
            return false;
        }
        if (async_do) {
            hr = wait_vss_async(async_do);
            async_do->Release();
            if (FAILED(hr)) {
                err_out = hex_hr("DoSnapshotSet::Wait", hr);
                release();
                return false;
            }
        }
    }

    impl_->created = true;
    for (const auto& item : added) {
        VSS_SNAPSHOT_PROP prop{};
        hr = impl_->comp->GetSnapshotProperties(item.second, &prop);
        if (SUCCEEDED(hr) && prop.m_pwszSnapshotDeviceObject) {
            std::wstring dev = prop.m_pwszSnapshotDeviceObject;
            while (!dev.empty() && dev.back() == L'\\') dev.pop_back();
            impl_->root_to_device[item.first] = std::move(dev);
            VssFreeSnapshotProperties(&prop);
        }
    }

    if (impl_->root_to_device.empty()) {
        err_out = "VSS created snapshot set but returned empty device paths.";
        release();
        return false;
    }
    return true;
}

}  // namespace ghazal
#endif
