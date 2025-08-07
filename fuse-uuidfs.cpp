// uuidfs.cpp
#define FUSE_USE_VERSION 31

#include <fuse3/fuse.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>

#include <string>
#include <unordered_map>
#include <mutex>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>

#include <nlohmann/json.hpp>

namespace fs = std::filesystem;
using json = nlohmann::json;

std::string backing_dir;

class UuidMapper {
    std::string mapping_file_;
    std::filesystem::file_time_type last_mtime_;
    std::unordered_map<std::string, std::string> uuid_to_name_;
    std::unordered_map<std::string, std::string> name_to_uuid_;
    std::mutex mutex_;

public:
    explicit UuidMapper(const std::string& data_root)
        : mapping_file_(data_root + "/.mapping.json") {
        load();
    }

    void refreshIfNeeded() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!fs::exists(mapping_file_)) return;
        auto mtime = fs::last_write_time(mapping_file_);
        if (mtime != last_mtime_) load();
    }

    void load() {
        uuid_to_name_.clear();
        name_to_uuid_.clear();
        if (!fs::exists(mapping_file_)) return;
        last_mtime_ = fs::last_write_time(mapping_file_);

        try {
            std::ifstream f(mapping_file_);
            json j;
            f >> j;
            for (auto& [uuid, name] : j.items()) {
                uuid_to_name_[uuid] = name;
                name_to_uuid_[name] = uuid;
            }
        } catch (...) {}
    }

    std::string resolveToUuid(const std::string& name) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = name_to_uuid_.find(name);
        if (it != name_to_uuid_.end()) return it->second;
        return name; // fallback: assume it's a UUID
    }

    std::string resolveToName(const std::string& uuid) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = uuid_to_name_.find(uuid);
        if (it != uuid_to_name_.end()) return it->second;
        return uuid; // fallback
    }

    std::vector<std::string> listAllNames() {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<std::string> names = { "mapping.json" };
        for (const auto& entry : fs::directory_iterator(backing_dir)) {
            if (!entry.is_directory()) continue;
            auto uuid = entry.path().filename().string();
            names.push_back(resolveToName(uuid));
        }
        return names;
    }

    std::string mappingFile() const { return mapping_file_; }

    bool checkAccess(uid_t uid, gid_t gid, int mode) {
        struct stat st;
        if (stat(mapping_file_.c_str(), &st) != 0) return false;
        if (mode == R_OK) {
            return (uid == st.st_uid && (st.st_mode & S_IRUSR)) ||
                   (gid == st.st_gid && (st.st_mode & S_IRGRP)) ||
                   (st.st_mode & S_IROTH);
        } else if (mode == W_OK) {
            return (uid == st.st_uid && (st.st_mode & S_IWUSR)) ||
                   (gid == st.st_gid && (st.st_mode & S_IWGRP)) ||
                   (st.st_mode & S_IWOTH);
        }
        return false;
    }
};

UuidMapper* mapper;

static std::string fullPath(const std::string& path) {
    if (path == "/.mapping.json") return mapper->mappingFile();

    std::string clean = path.substr(1);
    auto slash = clean.find('/');
    if (slash == std::string::npos) return "";

    std::string name = clean.substr(0, slash);
    std::string uuid = mapper->resolveToUuid(name);
    std::string subpath = clean.substr(slash + 1);
    return backing_dir + "/" + uuid + "/" + subpath;
}

static int fs_getattr(const char* path, struct stat* stbuf, struct fuse_file_info* fi) {
    (void) fi;
    mapper->refreshIfNeeded();
    memset(stbuf, 0, sizeof(struct stat));
    std::string p(path);

    if (p == "/") {
        stbuf->st_mode = S_IFDIR | 0555;
        stbuf->st_nlink = 2;
        return 0;
    }

    if (p == "/.mapping.json") {
        if (!mapper->checkAccess(fuse_get_context()->uid, fuse_get_context()->gid, R_OK))
            return -EACCES;
        return stat(mapper->mappingFile().c_str(), stbuf);
    }

    auto clean = p.substr(1);
    if (clean.find('/') == std::string::npos) {
        std::string uuid = mapper->resolveToUuid(clean);
        std::string real_path = backing_dir + "/" + uuid;
        return stat(real_path.c_str(), stbuf);
    }

    std::string real = fullPath(p);
    if (real.empty()) return -ENOENT;
    return stat(real.c_str(), stbuf);
}

static int fs_readdir(const char* path, void* buf, fuse_fill_dir_t filler,
                      off_t offset, struct fuse_file_info* fi, enum fuse_readdir_flags flags) {
    (void) offset;
    (void) fi;
    (void) flags;

    mapper->refreshIfNeeded();
    if (std::string(path) != "/") return -ENOENT;

    filler(buf, ".", nullptr, 0, FUSE_FILL_DIR_PLUS);
    filler(buf, "..", nullptr, 0, FUSE_FILL_DIR_PLUS);

    for (const auto& name : mapper->listAllNames()) {
        filler(buf, name.c_str(), nullptr, 0, FUSE_FILL_DIR_PLUS);
    }
    return 0;
}

static int fs_open(const char* path, struct fuse_file_info* fi) {
    mapper->refreshIfNeeded();
    std::string p(path);

    if (p == "/.mapping.json") {
        int mode = (fi->flags & O_WRONLY || fi->flags & O_RDWR) ? W_OK : R_OK;
        if (!mapper->checkAccess(fuse_get_context()->uid, fuse_get_context()->gid, mode))
            return -EACCES;
    }

    std::string real = (p == "/.mapping.json") ? mapper->mappingFile() : fullPath(p);
    if (real.empty()) return -ENOENT;

    int fd = open(real.c_str(), fi->flags);
    if (fd == -1) return -errno;
    fi->fh = fd;
    return 0;
}

static int fs_read(const char* path, char* buf, size_t size, off_t offset,
                   struct fuse_file_info* fi) {
    (void) path;
    int res = pread(fi->fh, buf, size, offset);
    return res < 0 ? -errno : res;
}

static int fs_write(const char* path, const char* buf, size_t size,
                    off_t offset, struct fuse_file_info* fi) {
    if (std::string(path) == "/.mapping.json") return -EACCES;
    int res = pwrite(fi->fh, buf, size, offset);
    return res < 0 ? -errno : res;
}

static int fs_release(const char* path, struct fuse_file_info* fi) {
    (void) path;
    close(fi->fh);
    return 0;
}

static int fs_flush(const char* path, struct fuse_file_info* fi) {
    (void) path;
    fsync(fi->fh);
    return 0;
}


static struct fuse_operations fs_oper = {};

int main(int argc, char* argv[]) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <backing_dir> <mountpoint>\n", argv[0]);
        return 1;
    }

    backing_dir = argv[1];
    mapper = new UuidMapper(backing_dir);

    fs_oper.getattr = fs_getattr;
    fs_oper.readdir = fs_readdir;
    fs_oper.open    = fs_open;
    fs_oper.read    = fs_read;
    fs_oper.write   = fs_write;
    fs_oper.flush   = fs_flush;
    fs_oper.release = fs_release;

    std::vector<char*> fuse_args;
    fuse_args.push_back(argv[0]);
    for (int i = 2; i < argc; ++i) {
        fuse_args.push_back(argv[i]);
    }

    return fuse_main(fuse_args.size(), fuse_args.data(), &fs_oper, nullptr);
}
