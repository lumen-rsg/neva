#!/usr/bin/env python3
"""
Create a minimal FAT32 disk image with test files for Neva OS.

Usage: python3 tools/mkfat32.py <output.img> [size_mb]

Creates a 1MB (default) FAT32 image with:
  - test.txt containing "Hello from FAT32!\n"
  - subdir/nested.txt containing "Nested file works!\n"
"""
import struct
import sys

BLOCK_SIZE = 512

def le16(v):
    return struct.pack('<H', v & 0xFFFF)

def le32(v):
    return struct.pack('<I', v & 0xFFFFFFFF)


def write_fat_entry(img, fat_offset, cluster, value):
    off = fat_offset + cluster * 4
    img[off:off+4] = le32(value)

def read_fat_entry(img, fat_offset, cluster):
    off = fat_offset + cluster * 4
    return struct.unpack('<I', img[off:off+4])[0]

def alloc_cluster(img, fat_offset, total_clusters):
    for c in range(2, total_clusters + 2):
        if read_fat_entry(img, fat_offset, c) == 0:
            write_fat_entry(img, fat_offset, c, 0x0FFFFFF8)  # EOF
            return c
    return 0

def cluster_offset(data_start, sectors_per_cluster, cluster):
    sector = data_start + (cluster - 2) * sectors_per_cluster
    return sector * BLOCK_SIZE

def make_dir_entry(name8, ext3, attr, first_cluster, file_size):
    entry = bytearray(32)
    entry[0:8] = name8
    entry[8:11] = ext3
    entry[11] = attr
    entry[13] = 0x01            # create time tenth
    entry[14:16] = le16(0x8000) # create time
    entry[16:18] = le16(0x5921) # create date
    entry[18:20] = le16(0x5921) # access date
    entry[20:22] = le16((first_cluster >> 16) & 0xFFFF)  # cluster high
    entry[22:24] = le16(0x8000) # modify time
    entry[24:26] = le16(0x5921) # modify date
    entry[26:28] = le16(first_cluster & 0xFFFF)            # cluster low
    entry[28:32] = le32(file_size)
    return entry


def create_fat32_image(output_path, size_mb=1):
    total_sectors = size_mb * 1024 * 1024 // BLOCK_SIZE
    img = bytearray(total_sectors * BLOCK_SIZE)

    # --- Boot Sector Parameters ---
    bytes_per_sector = 512
    sectors_per_cluster = 1
    reserved_sectors = 32
    num_fats = 1
    root_cluster = 2

    total_data_sectors = total_sectors - reserved_sectors
    fat_entries_per_sector = bytes_per_sector // 4
    total_clusters_est = total_data_sectors // sectors_per_cluster
    fat_size_sectors = (total_clusters_est + fat_entries_per_sector - 1) // fat_entries_per_sector
    if fat_size_sectors < 4:
        fat_size_sectors = 4

    data_start = reserved_sectors + num_fats * fat_size_sectors
    total_data_sectors = total_sectors - data_start
    total_clusters = total_data_sectors // sectors_per_cluster

    fat_offset = reserved_sectors * BLOCK_SIZE

    # --- Build Boot Sector (sector 0) ---
    bs = bytearray(BLOCK_SIZE)
    bs[0:3] = b'\xEB\x58\x90'
    bs[3:11] = b'NEVAOS32'
    bs[11:13] = le16(bytes_per_sector)
    bs[13] = sectors_per_cluster
    bs[14:16] = le16(reserved_sectors)
    bs[16] = num_fats
    bs[17:19] = le16(0)
    bs[19:21] = le16(0)
    bs[21] = 0xF8
    bs[22:24] = le16(0)
    bs[24:26] = le16(63)
    bs[26:28] = le16(255)
    bs[28:32] = le32(0)
    bs[32:36] = le32(total_sectors)
    bs[36:40] = le32(fat_size_sectors)
    bs[40:42] = le16(0)
    bs[42:44] = le16(0)
    bs[44:48] = le32(root_cluster)
    bs[48:50] = le16(1)
    bs[50:52] = le16(6)
    bs[64] = 0x80
    bs[65] = 0
    bs[66] = 0x29
    bs[67:71] = le32(0x12345678)
    bs[71:82] = b'NEVA       '
    bs[82:90] = b'FAT32   '
    bs[510:512] = le16(0xAA55)
    img[0:BLOCK_SIZE] = bs

    # --- Initialize FAT ---
    write_fat_entry(img, fat_offset, 0, 0x0FFFFFF8)  # Media descriptor
    write_fat_entry(img, fat_offset, 1, 0x0FFFFFFF)  # Reserved

    # --- Allocate clusters ---
    # Cluster 2 = root directory
    root_dir_cluster = 2
    write_fat_entry(img, fat_offset, root_dir_cluster, 0x0FFFFFF8)

    # Cluster 3 = test.txt content
    test_cluster = alloc_cluster(img, fat_offset, total_clusters)
    test_content = b'Hello from FAT32!\n'
    off = cluster_offset(data_start, sectors_per_cluster, test_cluster)
    img[off:off + len(test_content)] = test_content

    # Cluster 4 = subdir directory
    subdir_cluster = alloc_cluster(img, fat_offset, total_clusters)

    # Cluster 5 = subdir/nested.txt content
    nested_cluster = alloc_cluster(img, fat_offset, total_clusters)
    nested_content = b'Nested file works!\n'
    off = cluster_offset(data_start, sectors_per_cluster, nested_cluster)
    img[off:off + len(nested_content)] = nested_content

    # --- Build subdir directory (cluster 4) ---
    # "." entry points to self
    dot_entry = make_dir_entry(b'.       ', b'   ', 0x10, subdir_cluster, 0)
    # ".." entry points to root (cluster 0 = root in FAT32 convention)
    dotdot_entry = make_dir_entry(b'..      ', b'   ', 0x10, 0, 0)
    # nested.txt entry
    nested_entry = make_dir_entry(b'NESTED  ', b'TXT', 0x20, nested_cluster, len(nested_content))

    subdir_off = cluster_offset(data_start, sectors_per_cluster, subdir_cluster)
    img[subdir_off:subdir_off + 32] = dot_entry
    img[subdir_off + 32:subdir_off + 64] = dotdot_entry
    img[subdir_off + 64:subdir_off + 96] = nested_entry

    # --- Build root directory (cluster 2) ---
    root_off = cluster_offset(data_start, sectors_per_cluster, root_dir_cluster)

    # Volume label entry (first entry in root)
    vol_entry = bytearray(32)
    vol_entry[0:11] = b'NEVA       '
    vol_entry[11] = 0x08  # volume label attribute

    # test.txt entry
    test_entry = make_dir_entry(b'TEST    ', b'TXT', 0x20, test_cluster, len(test_content))

    # subdir entry (attribute = directory)
    subdir_dir_entry = make_dir_entry(b'SUBDIR  ', b'   ', 0x10, subdir_cluster, 0)

    img[root_off:root_off + 32] = vol_entry
    img[root_off + 32:root_off + 64] = test_entry
    img[root_off + 64:root_off + 96] = subdir_dir_entry

    # --- Write image ---
    with open(output_path, 'wb') as f:
        f.write(img)

    print(f"Created {output_path}: {size_mb}MB, {total_sectors} sectors, "
          f"{total_clusters} clusters, FAT at sector {reserved_sectors}, "
          f"data at sector {data_start}")
    print(f"  test.txt ({len(test_content)} bytes) at cluster {test_cluster}")
    print(f"  subdir/ (dir) at cluster {subdir_cluster}")
    print(f"  subdir/nested.txt ({len(nested_content)} bytes) at cluster {nested_cluster}")


if __name__ == '__main__':
    output = sys.argv[1] if len(sys.argv) > 1 else 'build-meson/disk.img'
    size = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    create_fat32_image(output, size)
