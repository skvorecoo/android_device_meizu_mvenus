/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <android-base/unique_fd.h>
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>

#include <cstring>
#include <string>

// Goodix calls this C++ symbol through its PLT with a 256-byte output buffer.
__attribute__((visibility("default"))) int get_force_path(char* path) {
    constexpr int notFound = 1080;
    DIR* dir = opendir("/dev/input");
    if (!dir) return notFound;
    int result = notFound;
    while (dirent* entry = readdir(dir)) {
        const char* node = entry->d_name;
        if (strncmp(node, "event", 5) != 0 || !node[5] ||
            strspn(node + 5, "0123456789") != strlen(node + 5)) continue;
        android::base::unique_fd fd(openat(dirfd(dir), node, O_RDONLY | O_CLOEXEC));
        char name[80] = {};
        if (fd < 0 || ioctl(fd.get(), EVIOCGNAME(sizeof(name) - 1), name) <= 0) continue;
        if (strcmp(name, "main_touch") && strcmp(name, "fts") && strcmp(name, "fts_ts") &&
            strcmp(name, "goodix_ts")) continue;
        std::string candidate = std::string("/dev/input/") + node;
        if (candidate.size() >= 256) continue;
        memcpy(path, candidate.c_str(), candidate.size() + 1);
        result = 0;
        break;
    }
    closedir(dir);
    return result;
}
