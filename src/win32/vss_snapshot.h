#pragma once
#ifdef _WIN32
#include <map>
#include <string>
#include <vector>

namespace ghazal {

/// Manages a live Volume Shadow Copy (VSS) snapshot set on Windows 7..11.
/// Safely no-ops (returns false) inside WinPE or if vssapi.dll is absent.
class VssSnapshotSet {
public:
    VssSnapshotSet() = default;
    ~VssSnapshotSet();
    VssSnapshotSet(const VssSnapshotSet&) = delete;
    VssSnapshotSet& operator=(const VssSnapshotSet&) = delete;

    /// Takes a crash-consistent snapshot of all given volume paths
    /// (e.g. "C:\\" or "\\\\?\\Volume{...}\\").
    bool create(const std::vector<std::wstring>& volume_roots, std::string& err_out);

    /// Returns the snapshot device object path (without trailing slash) for a given volume root,
    /// or empty if not snapshotted.
    std::wstring snapshot_device_for(const std::wstring& volume_root) const;

    void release();

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

}  // namespace ghazal
#endif
