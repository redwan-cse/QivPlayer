// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Minimal Android LpMetadata ("super" dynamic partition) scanner for QivPlayer's GMS packer microVM.
// Prints lines: "<name> <byte_offset> <byte_size>" for each linear single-extent logical partition.
#define _FILE_OFFSET_BITS 64
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define LP_GEOM_MAGIC 0x616c4467u
#define LP_HDR_MAGIC  0x414C5030u
#define LP_TARGET_LINEAR 0u

struct __attribute__((packed)) LpGeom {
    uint32_t magic;
    uint32_t struct_size;
    uint8_t checksum[32];
    uint32_t metadata_max_size;
    uint32_t metadata_slot_count;
    uint32_t logical_block_size;
};

struct __attribute__((packed)) LpTableDesc {
    uint32_t offset;
    uint32_t num_entries;
    uint32_t entry_size;
};

struct __attribute__((packed)) LpHeader {
    uint32_t magic;
    uint16_t major_version;
    uint16_t minor_version;
    uint32_t header_size;
    uint8_t header_checksum[32];
    uint32_t tables_size;
    uint8_t tables_checksum[32];
    struct LpTableDesc partitions;
    struct LpTableDesc extents;
    struct LpTableDesc groups;
    struct LpTableDesc block_devices;
};

struct __attribute__((packed)) LpPartition {
    char name[36];
    uint32_t attributes;
    uint32_t first_extent_index;
    uint32_t num_extents;
    uint32_t group_index;
};

struct __attribute__((packed)) LpExtent {
    uint64_t num_sectors;
    uint32_t target_type;
    uint64_t target_data;
    uint32_t target_source;
};

static int read_exact_at(int fd, uint64_t off, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, p + done, len - done, (off_t)(off + done));
        if (n <= 0) {
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <block_dev_or_img>\n", argv[0]);
        return 2;
    }
    int fd = open(argv[1], O_RDONLY);
    if (fd < 0) {
        return 1;
    }

    static const uint64_t kGeomOffsets[2] = {4096ULL, 0ULL};
    uint64_t hdr_off = 0ULL;
    struct LpGeom geom;
    memset(&geom, 0, sizeof(geom));
    int found_geom = 0;
    for (int i = 0; i < 2; ++i) {
        if (read_exact_at(fd, kGeomOffsets[i], &geom, sizeof(geom)) == 0 &&
            geom.magic == LP_GEOM_MAGIC &&
            geom.metadata_max_size >= 512u &&
            geom.metadata_max_size <= (16u * 1024u * 1024u)) {
            hdr_off = kGeomOffsets[i] + 8192ULL; // primary + backup geometry (4096 * 2)
            found_geom = 1;
            break;
        }
    }
    if (!found_geom) {
        close(fd);
        return 1;
    }

    struct LpHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    if (read_exact_at(fd, hdr_off, &hdr, sizeof(hdr)) != 0 ||
        hdr.magic != LP_HDR_MAGIC ||
        hdr.header_size < sizeof(hdr) ||
        hdr.tables_size == 0u ||
        hdr.tables_size > (16u * 1024u * 1024u)) {
        close(fd);
        return 1;
    }

    uint8_t *tables = (uint8_t *)malloc(hdr.tables_size);
    if (!tables) {
        close(fd);
        return 1;
    }
    if (read_exact_at(fd, hdr_off + hdr.header_size, tables, hdr.tables_size) != 0) {
        free(tables);
        close(fd);
        return 1;
    }

    if (hdr.partitions.entry_size < sizeof(struct LpPartition) ||
        hdr.extents.entry_size < sizeof(struct LpExtent)) {
        free(tables);
        close(fd);
        return 1;
    }

    for (uint32_t i = 0; i < hdr.partitions.num_entries; ++i) {
        uint64_t p_off = (uint64_t)hdr.partitions.offset + (uint64_t)i * hdr.partitions.entry_size;
        if (p_off + sizeof(struct LpPartition) > hdr.tables_size) {
            break;
        }
        struct LpPartition part;
        memcpy(&part, tables + p_off, sizeof(part));
        char name[37];
        memcpy(name, part.name, 36);
        name[36] = '\0';
        if (name[0] == '\0' || part.num_extents == 0u) {
            continue;
        }
        if (part.first_extent_index >= hdr.extents.num_entries) {
            continue;
        }
        uint64_t e_off = (uint64_t)hdr.extents.offset +
                         (uint64_t)part.first_extent_index * hdr.extents.entry_size;
        if (e_off + sizeof(struct LpExtent) > hdr.tables_size) {
            continue;
        }
        struct LpExtent ext;
        memcpy(&ext, tables + e_off, sizeof(ext));
        if (ext.target_type != LP_TARGET_LINEAR || ext.num_sectors == 0ULL) {
            continue;
        }
        uint64_t total_sectors = ext.num_sectors;
        if (ext.target_data > (UINT64_MAX / 512ULL) || total_sectors > (UINT64_MAX / 512ULL)) {
            continue;
        }
        /* Combine contiguous linear extents if split across multiple entries. */
        int overflow = 0;
        for (uint32_t k = 1u; k < part.num_extents; ++k) {
            uint32_t ei = part.first_extent_index + k;
            if (ei >= hdr.extents.num_entries) {
                break;
            }
            uint64_t ke_off = (uint64_t)hdr.extents.offset + (uint64_t)ei * hdr.extents.entry_size;
            if (ke_off + sizeof(struct LpExtent) > hdr.tables_size) {
                break;
            }
            struct LpExtent kext;
            memcpy(&kext, tables + ke_off, sizeof(kext));
            if (kext.target_type != LP_TARGET_LINEAR) {
                break;
            }
            if (ext.target_data > UINT64_MAX - total_sectors) {
                overflow = 1;
                break;
            }
            if (kext.target_data == ext.target_data + total_sectors) {
                if (kext.num_sectors > (UINT64_MAX / 512ULL) - total_sectors) {
                    overflow = 1;
                    break;
                }
                total_sectors += kext.num_sectors;
            } else {
                break;
            }
        }
        if (overflow) {
            continue;
        }
        printf("%s %llu %llu\n",
               name,
               (unsigned long long)(ext.target_data * 512ULL),
               (unsigned long long)(total_sectors * 512ULL));
    }

    free(tables);
    close(fd);
    return 0;
}
