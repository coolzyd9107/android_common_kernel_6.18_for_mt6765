// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <android-base/unique_fd.h>
#include <linux/loop.h>
#include <openssl/sha.h>
#include <sys/ioctl.h>
#include <sys/statvfs.h>
#include <sys/xattr.h>
#include <sys/reboot.h>
#include "../fs_mgr/fs_mgr_priv_boot_config.h"
#include "manifest.h"
#ifdef C4_EMULATOR_ONLY
#include "c4parts.h"
#endif

namespace c4gfx {
using android::base::unique_fd;
using android::base::ReadFileToString;
static constexpr unsigned long kRead = MS_RDONLY | MS_NOSUID | MS_NODEV;
static constexpr char kStage[] = "/dev/c4-display";

static constexpr char kControl[] = "/dev/.c4-ctl";
static constexpr char kLoop[] = "/dev/.c4-block";

// ForceNormalBoot() also gates attachment at the caller. Parse both sources
// with the same code used for fstab slot selection. Reject conflicts.
static bool normal_c4(const std::string& cmd, const std::string& cfg) {
    std::string slot, hardware, normal;
    auto accept=[](std::string& seen,const std::string& value) {
        if (value.empty() || (!seen.empty() && seen!=value)) return false;
        seen=value;
        return true;
    };
    auto read=[&](const auto& pairs) {
        for(const auto& [key,value]:pairs) {
            if(key=="androidboot.slot_suffix" && !accept(slot,value)) return false;
            if(key=="androidboot.hardware" && !accept(hardware,value)) return false;
            if(key=="androidboot.force_normal_boot" && !accept(normal,value)) return false;
            if(key=="androidboot.mode" && (value=="recovery" || value=="fastboot")) return false;
            if(key=="twrpfastboot" && value=="1") return false;
        }
        return true;
    };
    return read(fs_mgr_parse_cmdline(cmd)) && read(fs_mgr_parse_proc_bootconfig(cfg)) &&
        normal=="1" && (slot=="_a" || slot=="_b") &&
        (hardware=="mt6765" || hardware=="mt6762");
}

static bool matches(const std::string& cmd,const std::string& cfg) {
    std::string compat;
    return normal_c4(cmd,cfg) &&
        ReadFileToString("/sys/firmware/devicetree/base/compatible", &compat) &&
        compat.compare(0,sizeof("keenplus,c4"),"keenplus,c4",sizeof("keenplus,c4"))==0;
}

static bool valid(int fd, size_t bytes, const unsigned char* digest, bool readonly, gid_t group=0) {
    struct stat st{};
    struct statvfs v{};
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid || st.st_gid!=group ||
        (st.st_mode & 07022) || st.st_size != static_cast<off_t>(bytes) ||
        (readonly && (fstatvfs(fd, &v) || !(v.f_flag & ST_RDONLY) || (v.f_flag & ST_NOEXEC)))) return false;
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    unsigned char block[8192], out[SHA256_DIGEST_LENGTH];
    size_t off=0;
    while (off < bytes) {
        ssize_t n=TEMP_FAILURE_RETRY(pread(fd,block,sizeof(block),off));
        if (n <= 0) return false;
        SHA256_Update(&ctx,block,n);
        off+=static_cast<size_t>(n);
    }
    SHA256_Final(out,&ctx);
    return off == bytes && !memcmp(out,digest,sizeof(out));
}

static bool file_ok(const char* path, size_t size, const unsigned char* hash,gid_t group=0) {
    unique_fd fd(open(path,O_CLOEXEC|O_RDONLY|O_NOFOLLOW));
    return valid(fd.get(),size,hash,true,group);
}

// Use a free loop device and the kernel's actual minor number, including max_part.
// The backing file is never opened for writing. LOOP_CONFIGURE is atomic.
static bool mount_image(int backing,const char* path) {
    if (mknod(kControl,S_IFCHR|0600,makedev(10,237))) return false;
    unique_fd ctl(open(kControl,O_CLOEXEC|O_RDWR|O_NOFOLLOW));
    unlink(kControl);
    if (!ctl.ok()) return false;
    int i=ioctl(ctl,LOOP_CTL_GET_FREE);
    if (i < 0) return false;
    std::string dev;
    unsigned maj=0,min=0;
    if (!ReadFileToString("/sys/block/loop"+std::to_string(i)+"/dev",&dev) ||
        sscanf(dev.c_str(),"%u:%u",&maj,&min)!=2 || maj!=7 || min >= (1u<<20)) return false;
    if (mknod(kLoop,S_IFBLK|0600,makedev(maj,min))) return false;
    unique_fd loop(open(kLoop,O_CLOEXEC|O_RDONLY|O_NOFOLLOW));
    struct loop_config c{};
    c.fd=static_cast<__u32>(backing);
    c.info.lo_flags=LO_FLAGS_READ_ONLY|LO_FLAGS_AUTOCLEAR;
    bool ok=loop.ok() && ioctl(loop,LOOP_CONFIGURE,&c)==0 && mount(kLoop,path,"erofs",kRead,nullptr)==0;
    int e=errno;
    unlink(kLoop);
    errno=e;
    return ok;
}

static bool check_file(const Item& f) {
    return file_ok(f.path,f.len,f.sha,f.group);
}
static void rollback_n(size_t count) {
    for (size_t i = count; i-- > 0;) {
        if (umount(kEntries[i].mnt.dest) || !check_file(kEntries[i].old_f))
            PLOG(FATAL) << "C4 HWC: failed to restore original vendor file " << kEntries[i].mnt.dest;
    }
}
static bool readonly_bind(const Pair& item) {
    struct stat a{},b{};
    struct statvfs v{};
    constexpr unsigned long flags=ST_RDONLY|ST_NOSUID|ST_NODEV;
    unique_fd src(open(item.src,O_CLOEXEC|O_RDONLY|O_NOFOLLOW));
    unique_fd dst(open(item.dest,O_CLOEXEC|O_RDONLY|O_NOFOLLOW));
    return src.ok() && dst.ok() && !fstat(src.get(),&a) && !fstat(dst.get(),&b)
        && S_ISREG(a.st_mode) && (a.st_mode&07777)==item.mode && (item.mode==0644 || item.mode==0600) && a.st_dev==b.st_dev
        && a.st_ino==b.st_ino && !fstatvfs(dst.get(),&v) && (v.f_flag&flags)==flags;
}
static bool attach(int fd, int fail_at=-1) {
    if (!valid(fd,kImageLen,kImageSHA,false)) {
        LOG(ERROR) << "C4 HWC: invalid device overlay image";
        return false;
    }
    bool all_new = true;
    for (size_t i = 0; i < kEntryCount; ++i) {
        if (!check_file(kEntries[i].new_f)) {
            all_new = false;
            break;
        }
    }
    if (all_new) {
        LOG(INFO) << "C4 HWC: compatible vendor overlays already present";
        return true;
    }
    for (size_t i = 0; i < kEntryCount; ++i) {
        if (!check_file(kEntries[i].old_f)) {
            LOG(ERROR) << "C4 HWC: unknown or inaccessible vendor file " << kEntries[i].old_f.path;
            return false;
        }
    }
    if (mkdir(kStage,0700)) return false;
    if (!mount_image(fd,kStage)) {
        PLOG(ERROR) << "C4 HWC: read-only EROFS";
        rmdir(kStage);
        return false;
    }
    size_t bound = 0;
    bool ok = true;
    for (size_t i = 0; i < kEntryCount; ++i) {
        const auto& e = kEntries[i];
        bool one = check_file(e.staged) && fail_at != 0 &&
            mount(e.mnt.src, e.mnt.dest, nullptr, MS_BIND, nullptr) == 0;
        if (one) ++bound;
        if (!one || fail_at == 1 || !readonly_bind(e.mnt) || !check_file(e.new_f)) {
            ok = false;
            break;
        }
    }
    if (umount(kStage)) ok=false;
    rmdir(kStage);
    if (!ok) {
        if (bound) rollback_n(bound);
        return false;
    }
    LOG(WARNING) << "C4 HWC: verified read-only vendor overlay set count=" << kEntryCount << " vendor-only";
    return true;
}
#ifdef C4_EMULATOR_ONLY
static bool test_args() {
    const std::string a="androidboot.slot_suffix=_a androidboot.hardware=mt6765 androidboot.force_normal_boot=1";
    const std::string b="androidboot.slot_suffix=_b androidboot.hardware=mt6762 androidboot.force_normal_boot=1";
    const std::string cfg="androidboot.slot_suffix = \"_b\"\nandroidboot.hardware = \"mt6765\"\nandroidboot.force_normal_boot = \"1\"\n";
    return normal_c4(a,"") && normal_c4(b,"") && normal_c4("",cfg) &&
        !normal_c4(a,cfg) && !normal_c4("","") && !normal_c4(b+" twrpfastboot=1","") &&
        !normal_c4(a+" androidboot.mode=recovery","") && !normal_c4(a+" androidboot.hardware=other","") &&
        !normal_c4("androidboot.slot_suffix=_x androidboot.hardware=mt6762 androidboot.force_normal_boot=1","");
}
// Exercise expiry on the same GKI. Never included in the hardware image.
static bool test_timer() {
    constexpr char path[]="/sys/power/wake_lock";
    constexpr char line[]="c4_qemu_expiry 450000000";
    std::string held;
    unique_fd fd(open(path,O_CLOEXEC|O_WRONLY));
    if(!fd.ok() || TEMP_FAILURE_RETRY(write(fd.get(),line,sizeof(line)-1)) !=
         static_cast<ssize_t>(sizeof(line)-1))return false;
    fd.reset();
    if(!ReadFileToString(path,&held) || held.find("c4_qemu_expiry")==std::string::npos)return false;
    usleep(850000);
    return ReadFileToString(path,&held) && held.find("c4_qemu_expiry")==std::string::npos;
}
static bool all_old() {
    for (size_t i = 0; i < kEntryCount; ++i)
        if (!check_file(kEntries[i].old_f)) return false;
    return true;
}
static bool all_new() {
    for (size_t i = 0; i < kEntryCount; ++i)
        if (!check_file(kEntries[i].new_f)) return false;
    return true;
}
static void emulate() {
    unique_fd vendor(open("/fixture.erofs",O_CLOEXEC|O_RDONLY));
    unique_fd image(open("/c4-display.erofs",O_CLOEXEC|O_RDONLY));
    bool ok=test_args();
    LOG(ERROR) << "C4_AB_BOOTCONFIG " << (ok?"PASS":"FAIL");
    ok=ok && c4parts::test();
    LOG(ERROR) << "C4_LP_LAYOUT " << (ok?"PASS":"FAIL");
    ok=ok && vendor.ok() && image.ok() &&
        !mkdir("/dev/c4-fixture",0700) && mount_image(vendor.get(),"/dev/c4-fixture") &&
        !mount(nullptr,"/dev/c4-fixture",nullptr,MS_REMOUNT|MS_BIND|MS_RDONLY|MS_NODEV,nullptr) &&
        !attach(vendor.get()) && all_old();
    Item bad=kEntries[0].old_f;
    bad.sha[0]^=1;
    ok=ok && !check_file(bad) && !file_ok(kEntries[0].old_f.path,kEntries[0].old_f.len,kEntries[0].old_f.sha,2000);
    const char* alt="/dev/c4-fixture/foreign";
    ok=ok && !mount(alt,kEntries[0].old_f.path,nullptr,MS_BIND,nullptr) && !attach(image.get()) &&
        !check_file(kEntries[0].new_f) && !umount(kEntries[0].old_f.path) && all_old();
    LOG(ERROR) << "C4_VENDOR_REJECT " << (ok?"PASS":"FAIL");
    int passed=0;
    for(int i=0;ok && i<2;i++){
        ok=!attach(image.get(),i) && all_old();
        if(ok) ++passed;
    }
    ok=ok && passed==2 && attach(image.get()) && attach(image.get());
    image.reset();
    if(ok)ok=!unlink("/c4-display.erofs") && all_new();
    if(ok){rollback_n(kEntryCount);ok=all_old() && !umount("/dev/c4-fixture");}
    bool timer=test_timer();
    LOG(ERROR) << "C4_WAKELOCK_EXPIRY " << (timer ? "PASS" : "FAIL");
    ok = ok && timer;
    LOG(ERROR) << "C4_HWC_FIXTURE " << (ok ? "PASS" : "FAIL") << " rollback=" << passed;
    reboot(RB_POWER_OFF);
    _exit(2);
}
#endif
}
