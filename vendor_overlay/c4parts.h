// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <fs_mgr_dm_linear.h>
#include <fstab/fstab.h>
#include <libdm/dm.h>
#include <liblp/liblp.h>

namespace c4parts {
using android::fs_mgr::FstabEntry;
using android::fs_mgr::LpMetadata;

// The mounted system's skip_mount.cfg has already been applied. A live
// mapping (including snapshots or DSU) always wins. Missing metadata, an
// existing extent, AVB errors and filesystem errors are never "optional".
static bool absent(const FstabEntry& entry, const LpMetadata* lp) {
    if (!lp || !entry.fs_mgr_flags.logical ||
        (entry.mount_point!="/product" && entry.mount_point!="/system_ext")) return false;
    const auto base=entry.mount_point.substr(1);
    if (entry.blk_device!=base+"_a" && entry.blk_device!=base+"_b") return false;
    for (const auto& part:lp->partitions) {
        if (android::fs_mgr::GetPartitionName(part)==entry.blk_device)
            return part.num_extents==0;
    }
    return true;
}

static inline void select_partitions(android::fs_mgr::Fstab& entries,const std::string& super) {
    std::unique_ptr<LpMetadata> lp;
    bool loaded=false;
    auto drop=[&](const FstabEntry& entry) {
        if (!entry.fs_mgr_flags.logical ||
            (entry.mount_point!="/product" && entry.mount_point!="/system_ext")) return false;
        if (android::dm::DeviceMapper::Instance().GetState(entry.blk_device)!=
            android::dm::DmDeviceState::INVALID) return false;
        if (!loaded) {
            lp=android::fs_mgr::ReadCurrentMetadata(super);
            loaded=true;
        }
        if (!absent(entry,lp.get())) return false;
        LOG(INFO) << "C4 LP: no separate " << entry.blk_device << ", keep system layout";
        return true;
    };
    entries.erase(std::remove_if(entries.begin(),entries.end(),drop),entries.end());
}
#ifdef C4_EMULATOR_ONLY
static inline bool test() {
    LpMetadata lp{};
    FstabEntry e{};
    e.fs_mgr_flags.logical=true;
    for (auto suffix:{"_a","_b"}) {
        for (auto name:{"product","system_ext","system","vendor"}) {
            lp.partitions.clear();
            e.mount_point=std::string("/")+name;
            e.blk_device=std::string(name)+suffix;
            const bool optional=e.mount_point=="/product" || e.mount_point=="/system_ext";
            if (absent(e,nullptr) || absent(e,&lp)!=optional) return false;
            lp.partitions.emplace_back();
            auto& part=lp.partitions.back();
            strlcpy(part.name,e.blk_device.c_str(),sizeof(part.name));
            if (absent(e,&lp)!=optional) return false;
            part.num_extents=1;
            if (absent(e,&lp)) return false;
        }
    }
    return true;
}
#endif
}
