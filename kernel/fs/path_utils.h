#ifndef RISC_V_PATH_UTILS_H
#define RISC_V_PATH_UTILS_H

#include "../types.h"
#include "../mm/kalloc/kalloc.h"
#include "../mm/mem.h"

static constexpr uint64_t PATH_MAX = 4096;

inline char* kstrdup(const char* src, uint64_t maxLen = PATH_MAX) {
    if (!src) return nullptr;
    uint64_t len = 0;
    while (src[len] != '\0') {
        len++;
        if (len > maxLen) return nullptr;
    }
    char* dst = (char*)MemoryAllocator::kmalloc(len + 1);
    if (!dst) return nullptr;
    memcpy(dst, src, len + 1);
    return dst;
}

inline char* kstrdup_user(const char* userSrc, uint64_t maxLen = PATH_MAX) {
    if (!userSrc) return nullptr;

    uint64_t len = 0;
    while (userSrc[len] != '\0') {
        len++;
        if (len > maxLen) return nullptr;
    }

    char* dst = (char*)MemoryAllocator::kmalloc(len + 1);
    if (!dst) return nullptr;
    memcpy(dst, userSrc, len + 1);
    return dst;
}

struct AutoPath {
    char* path;
    explicit AutoPath(char* p) : path(p) {}
    ~AutoPath() {
        if (path) MemoryAllocator::kfree(path);
    }
    AutoPath(const AutoPath&) = delete;
    AutoPath& operator=(const AutoPath&) = delete;
    operator char*() const { return path; }
    operator const char*() const { return path; }
    bool valid() const { return path != nullptr; }
};

inline char* path_normalize(const char* base, const char* path) {
    char* temp = (char*)MemoryAllocator::kmalloc(PATH_MAX + 1);
    if (!temp) return nullptr;

    uint64_t len = 0;

    if (path[0] == '/') {
        temp[0] = '/';
        temp[1] = '\0';
        len = 1;
    }
    else {
        uint64_t baseLen = strlen(base);
        if (baseLen > PATH_MAX) {
            MemoryAllocator::kfree(temp);
            return nullptr;
        }
        memcpy(temp, base, baseLen + 1);
        len = baseLen;
    }

    char* component = (char*)MemoryAllocator::kmalloc(PATH_MAX + 1);
    if (!component) {
        MemoryAllocator::kfree(temp);
        return nullptr;
    }

    const char* p = (path[0] == '/') ? path + 1 : path;

    while (*p != '\0') {
        uint64_t cLen = 0;
        while (*p != '\0' && *p != '/' && cLen < PATH_MAX)
            component[cLen++] = *p++;
        component[cLen] = '\0';
        if (*p == '/') p++;
        if (cLen == 0) continue;

        if (strcmp(component, ".") == 0) {
            continue;
        }
        if (strcmp(component, "..") == 0) {
            if (len > 1) {
                len--;
                while (len > 0 && temp[len] != '/')
                    len--;
                if (len == 0) len = 1;
                temp[len] = '\0';
            }
        }
        else {
            if ((len > 1 && temp[len-1] != '/') || (len == 1 && temp[0] != '/'))
                temp[len++] = '/';

            if (len + cLen <= PATH_MAX) {
                memcpy(temp + len, component, cLen);
                len += cLen;
                temp[len] = '\0';
            } else {
                MemoryAllocator::kfree(component);
                MemoryAllocator::kfree(temp);
                return nullptr;
            }
        }
    }

    MemoryAllocator::kfree(component);

    if (len == 0) {
        temp[0] = '/';
        temp[1] = '\0';
    }

    char* result = kstrdup(temp, PATH_MAX);
    MemoryAllocator::kfree(temp);
    return result;
}


inline char* path_combine(const char* base, const char* relative, uint64_t maxLen = PATH_MAX) {
    if (!base && !relative) return nullptr;
    if (!base || base[0] == '\0') return kstrdup(relative, maxLen);
    if (!relative || relative[0] == '\0') return kstrdup(base, maxLen);

    if (relative[0] == '/') {
        return kstrdup(relative, maxLen);
    }

    uint64_t baseLen = strlen(base);
    uint64_t relLen  = strlen(relative);

    bool needsSlash = (base[baseLen - 1] != '/');
    uint64_t totalLen = baseLen + (needsSlash ? 1 : 0) + relLen;

    if (totalLen > maxLen) return nullptr;

    char* dst = (char*)MemoryAllocator::kmalloc(totalLen + 1);
    if (!dst) return nullptr;

    memcpy(dst, base, baseLen);
    uint64_t offset = baseLen;

    if (needsSlash) {
        dst[offset++] = '/';
    }

    memcpy(dst + offset, relative, relLen + 1);

    return dst;
}
#endif