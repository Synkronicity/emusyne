#include <cstdlib>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <cerrno>
#include <filesystem>

#include "buf.h"
#include "file_exists.h"

void BUF::allocate(size_t insize)
{
    if (ptr != nullptr) {
        free(ptr);
        ptr = nullptr;
    }
    dirty = 0;
    if (insize == 0) {
        ptr = nullptr;
        size = 0;
        return;
    }
    ptr = malloc(insize);
    size = insize;
}

void BUF::del() {
    if (ptr)
        free(ptr);
    ptr = nullptr;
    size = 0;
}

void BUF::copy(const BUF* src) {
    if (src->ptr == nullptr) {
        del();
        return;
    }
    allocate(src->size);
    if (src->size > 0)
        memcpy(ptr, src->ptr, src->size);
}

int read_file_buf::read(const char *fname, const char *fpath)
{
    char OUTPATH[500];
    if (fname == nullptr) {
        snprintf(OUTPATH, sizeof(OUTPATH), "%s", fpath ? fpath : "");
        snprintf(path, sizeof(path), "%s", fpath ? fpath : "");
        name[0] = 0;
    }
    else {
        snprintf(OUTPATH, sizeof(OUTPATH), "%s/%s", fpath ? fpath : "", fname);
        snprintf(name, sizeof(name), "%s", fname);
        snprintf(path, sizeof(path), "%s", fpath ? fpath : "");
    }
    if (!file_exists(OUTPATH)) {
        printf("\nFILE \"%s\" NOT FOUND", OUTPATH);
        return 0;
    }
    std::error_code size_error;
    file_size = std::filesystem::file_size(OUTPATH, size_error);
    if (size_error || file_size > SIZE_MAX) {
        printf("\nFILE \"%s\" SIZE COULD NOT BE READ", OUTPATH);
        return 0;
    }
    //printf("\nFILE %s", OUTPATH);

    FILE *fil = fopen(OUTPATH, "rb");
    if (!fil) {
        printf("\nFILE \"%s\" EXISTS BUT WOULD NOT OPEN (errno=%d %s)", OUTPATH, errno, strerror(errno));
        return 0;
    }
    buf.allocate(static_cast<size_t>(file_size));
    if (file_size && (!buf.ptr || fread(buf.ptr, sizeof(char), buf.size, fil) != buf.size)) {
        fclose(fil);
        buf.del();
        return 0;
    }

    fclose(fil);
    reference_only = false;
    return 1;
}

i32 read_file_buf::reference(const char *fname, const char *fpath, u64 offset, u64 size) {
    char full_path[500];
    if (fname == nullptr) {
        snprintf(full_path, sizeof(full_path), "%s", fpath ? fpath : "");
        snprintf(path, sizeof(path), "%s", fpath ? fpath : "");
        name[0] = 0;
    } else {
        snprintf(full_path, sizeof(full_path), "%s/%s", fpath ? fpath : "", fname);
        snprintf(name, sizeof(name), "%s", fname);
        snprintf(path, sizeof(path), "%s", fpath ? fpath : "");
    }
    std::error_code error;
    const u64 physical_size = std::filesystem::file_size(full_path, error);
    if (error || offset > physical_size || (!size && offset == physical_size) || size > physical_size - offset)
        return 0;
    file_offset = offset;
    file_size = size ? size : physical_size - offset;
    buf.del();
    pos = 0;
    reference_only = true;
    return 1;
}

void read_file_buf::reference_image(const char *fname, const char *fpath, u64 offset, u64 size) {
    snprintf(name, sizeof(name), "%s", fname ? fname : "");
    snprintf(path, sizeof(path), "%s", fpath ? fpath : "");
    file_offset = offset;
    file_size = size;
    buf.del();
    pos = 0;
    reference_only = true;
}

void multi_file_set::clear() {
    files.clear();
    disc_toc.clear();
    has_disc_image = false;
    disc_image.release();
    disc_rd = {};
    disc_source.reset();
    disc_files.reset();
    nvram = nullptr;
    nvram_bytes = 0;
}


void multi_file_set::add(const char *fname, const char *fpath) {
    auto &r = files.emplace_back();
    if (!r.read(fname, fpath)) {
        printf("\nERROR GETTING FILE %s", fname);
    }
}

void multi_file_set::add_reference(const char *fname, const char *fpath, u64 offset, u64 size) {
    auto &file = files.emplace_back();
    if (!file.reference(fname, fpath, offset, size)) printf("\nERROR REFERENCING FILE %s", fname ? fname : fpath);
}

void multi_file_set::add_from_buf(const char *fname, const char *fpath, const void *ptr, size_t size)
{
    auto &r = files.emplace_back();
    snprintf(r.name, sizeof(r.name), "%s", fname ? fname : "");
    snprintf(r.path, sizeof(r.path), "%s", fpath ? fpath : "");
    r.pos = 0;
    r.file_size = size;
    r.reference_only = false;
    r.buf.allocate(size);
    if (size > 0 && ptr)
        memcpy(r.buf.ptr, ptr, size);
}
