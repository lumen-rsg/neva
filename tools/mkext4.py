#!/usr/bin/env python3
"""
Create a minimal ext4 disk image with test files for Neva OS.

Usage: python3 tools/mkext4.py <output.img> [size_mb]

Creates an ext4 image with:
  - test.txt containing "Hello from ext4!\n"
  - subdir/ directory
  - subdir/nested.txt containing "ext4 subdir works!\n"

With size_mb >= 16, creates multiple block groups and places
nested.txt in group 1 to test cross-group lookups.

Uses extents (no indirect blocks). Block size = 1024.
"""
import struct
import sys

BLOCK_SIZE = 1024
SECTOR_SIZE = 512

def le16(v):
    return struct.pack('<H', v & 0xFFFF)

def le32(v):
    return struct.pack('<I', v & 0xFFFFFFFF)

def le64(v):
    return struct.pack('<Q', v & 0xFFFFFFFFFFFFFFFF)


def write_block(img, block_num, data):
    """Write data to a specific block in the image."""
    off = block_num * BLOCK_SIZE
    buf = bytearray(BLOCK_SIZE)
    buf[:len(data)] = data
    img[off:off + BLOCK_SIZE] = buf


def make_superblock(blocks_count, blocks_per_group, inodes_per_group,
                    inode_size, first_data_block, num_groups):
    """Build ext4 superblock (first 128 bytes)."""
    sb = bytearray(1024)

    struct.pack_into('<I', sb, 0,  inodes_per_group * num_groups)  # s_inodes_count
    struct.pack_into('<I', sb, 4,  blocks_count)                    # s_blocks_count_lo
    struct.pack_into('<I', sb, 8,  0)                                # s_r_blocks_count_lo
    struct.pack_into('<I', sb, 12, blocks_count - 10)               # s_free_blocks_count_lo
    struct.pack_into('<I', sb, 16, inodes_per_group * num_groups - 5) # s_free_inodes_count
    struct.pack_into('<I', sb, 20, first_data_block)                # s_first_data_block
    struct.pack_into('<I', sb, 24, 0)  # s_log_block_size (0 = 1024)
    struct.pack_into('<I', sb, 28, 0)  # s_log_cluster_size
    struct.pack_into('<I', sb, 32, blocks_per_group)                 # s_blocks_per_group
    struct.pack_into('<I', sb, 36, blocks_per_group)                 # s_clusters_per_group
    struct.pack_into('<I', sb, 40, inodes_per_group)                 # s_inodes_per_group
    struct.pack_into('<I', sb, 44, 0)  # s_mtime
    struct.pack_into('<I', sb, 48, 0)  # s_wtime
    struct.pack_into('<H', sb, 52, 1)  # s_mnt_count
    struct.pack_into('<H', sb, 54, 20) # s_max_mnt_count
    struct.pack_into('<H', sb, 56, 0xEF53) # s_magic
    struct.pack_into('<H', sb, 58, 1)  # s_state (valid)
    struct.pack_into('<H', sb, 60, 1)  # s_errors (continue)
    struct.pack_into('<H', sb, 62, 0)  # s_minor_rev_level
    struct.pack_into('<I', sb, 64, 0)  # s_lastcheck
    struct.pack_into('<I', sb, 68, 0)  # s_checkinterval
    struct.pack_into('<I', sb, 72, 0)  # s_creator_os (Linux)
    struct.pack_into('<I', sb, 76, 1)  # s_rev_level (dynamic)
    struct.pack_into('<H', sb, 80, 0)  # s_def_resuid
    struct.pack_into('<H', sb, 82, 0)  # s_def_resgid
    struct.pack_into('<I', sb, 84, 11) # s_first_ino
    struct.pack_into('<H', sb, 88, inode_size) # s_inode_size
    struct.pack_into('<H', sb, 90, 0)  # s_block_group_nr
    struct.pack_into('<I', sb, 92, 0)  # s_feature_compat
    struct.pack_into('<I', sb, 96, 0x40) # s_feature_incompat (EXTENTS)
    struct.pack_into('<I', sb, 100, 0) # s_feature_ro_compat
    # UUID (16 bytes at offset 104)
    sb[104:120] = b'\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f\x10'
    # Volume name (16 bytes at offset 120)
    sb[120:136] = b'NEVAEXT4\x00\x00\x00\x00\x00\x00\x00\x00'

    return sb


def make_bgd(inode_table_block, free_blocks, free_inodes, used_dirs):
    """Build a single block group descriptor (32 bytes)."""
    bgd = bytearray(32)
    struct.pack_into('<I', bgd, 0,  0)                  # bg_block_bitmap_lo
    struct.pack_into('<I', bgd, 4,  0)                  # bg_inode_bitmap_lo
    struct.pack_into('<I', bgd, 8,  inode_table_block)   # bg_inode_table_lo
    struct.pack_into('<H', bgd, 12, free_blocks)         # bg_free_blocks_count_lo
    struct.pack_into('<H', bgd, 14, free_inodes)         # bg_free_inodes_count_lo
    struct.pack_into('<H', bgd, 16, used_dirs)           # bg_used_dirs_count_lo
    return bgd


def make_inode(mode, size_lo, size_hi, extent_root_bytes):
    """Build an ext4 inode (256 bytes)."""
    inode = bytearray(256)
    struct.pack_into('<H', inode, 0, mode)      # i_mode
    struct.pack_into('<H', inode, 2, 0)         # i_uid
    struct.pack_into('<I', inode, 4, size_lo)    # i_size_lo
    struct.pack_into('<H', inode, 26,
                     2 if (mode & 0xF000) == 0x4000 else 1)  # i_links_count
    struct.pack_into('<I', inode, 108, size_hi)  # i_size_high
    # i_block[15] at offset 40 — extent root (60 bytes)
    inode[40:100] = extent_root_bytes
    return inode


def make_extent_header(entries, depth):
    """Build an extent header (12 bytes)."""
    hdr = bytearray(12)
    struct.pack_into('<H', hdr, 0, 0xA30A)   # eh_magic
    struct.pack_into('<H', hdr, 2, entries)   # eh_entries
    struct.pack_into('<H', hdr, 4, entries)   # eh_max (simplified)
    struct.pack_into('<H', hdr, 6, depth)     # eh_depth
    return hdr


def make_extent(logical_block, length, physical_block):
    """Build a single extent entry (12 bytes)."""
    ext = bytearray(12)
    struct.pack_into('<I', ext, 0, logical_block)
    struct.pack_into('<H', ext, 4, length)
    struct.pack_into('<H', ext, 6, 0)  # ee_start_hi
    struct.pack_into('<I', ext, 8, physical_block)
    return ext


def make_dir_entry(inode_num, name, file_type, rec_len=0):
    """Build an ext4_dir_entry_2."""
    name_bytes = name.encode('ascii')
    name_len = len(name_bytes)
    min_len = 8 + name_len
    if rec_len == 0:
        rec_len = (min_len + 3) & ~3

    entry = bytearray(rec_len)
    struct.pack_into('<I', entry, 0, inode_num)
    struct.pack_into('<H', entry, 4, rec_len)
    entry[6] = name_len
    entry[7] = file_type
    entry[8:8 + name_len] = name_bytes
    return entry


def write_inode(img, inode_data, inode_num, inodes_per_group, inode_size,
                itable_blocks_per_group, group_layouts):
    """Write an inode to the correct group's inode table."""
    group = (inode_num - 1) // inodes_per_group
    index = (inode_num - 1) % inodes_per_group
    itable_start = group_layouts[group]['inode_table']

    byte_off = index * inode_size
    block_off = byte_off // BLOCK_SIZE
    off_in_block = byte_off % BLOCK_SIZE
    abs_block = itable_start + block_off

    # Read existing block, patch inode, write back
    start = abs_block * BLOCK_SIZE
    block_data = bytearray(img[start:start + BLOCK_SIZE])
    block_data[off_in_block:off_in_block + inode_size] = inode_data
    write_block(img, abs_block, block_data)


def create_ext4_image(output_path, size_mb=1):
    total_blocks = size_mb * 1024 * 1024 // BLOCK_SIZE
    total_sectors = total_blocks * (BLOCK_SIZE // SECTOR_SIZE)
    img = bytearray(total_sectors * SECTOR_SIZE)

    # Geometry
    blocks_per_group = 8192   # standard for 1k blocks
    inodes_per_group = 16     # minimal
    inode_size = 256
    first_data_block = 1      # block_size == 1024

    num_groups = max(1, (total_blocks + blocks_per_group - 1) // blocks_per_group)

    inode_blocks = (inodes_per_group * inode_size + BLOCK_SIZE - 1) // BLOCK_SIZE  # 4

    # Compute per-group layout
    group_layouts = []
    for g in range(num_groups):
        group_start = g * blocks_per_group
        if g == 0:
            sb_block = first_data_block       # block 1
            bgdt_block = sb_block + 1         # block 2
            bbm_block = bgdt_block + 1        # block 3
            ibm_block = bbm_block + 1         # block 4
            itable_start = ibm_block + 1      # block 5
        else:
            # No backup superblock or BGD for minimal image
            bbm_block = group_start
            ibm_block = bbm_block + 1
            itable_start = ibm_block + 1

        data_start = itable_start + inode_blocks
        group_layouts.append({
            'start': group_start,
            'bbm_block': bbm_block,
            'ibm_block': ibm_block,
            'inode_table': itable_start,
            'data_start': data_start,
        })

    # ---- Write Superblock ----
    sb = make_superblock(total_blocks, blocks_per_group, inodes_per_group,
                         inode_size, first_data_block, num_groups)
    write_block(img, group_layouts[0]['start'] + first_data_block, sb[:1024])

    # ---- Write Block Group Descriptor Table ----
    bgdt = bytearray()
    for g in range(num_groups):
        gl = group_layouts[g]
        group_end = min((g + 1) * blocks_per_group, total_blocks)
        metadata_blocks = gl['data_start'] - gl['start']
        # Will be updated after data blocks are assigned
        bgd = make_bgd(gl['inode_table'], 0, 0, 0)
        bgdt += bgd

    bgdt_block = group_layouts[0]['start'] + first_data_block + 1
    # Pad BGD to block size
    bgdt_padded = bytearray(BLOCK_SIZE)
    bgdt_padded[:len(bgdt)] = bgdt
    write_block(img, bgdt_block, bgdt_padded)

    # ---- Assign data blocks per group ----
    # Track next available data block per group
    next_data = [gl['data_start'] for gl in group_layouts]

    def alloc_data_block(group):
        b = next_data[group]
        next_data[group] += 1
        return b

    # Inode assignments:
    # Group 0: inode 1 = bad blocks, 2 = root dir, 3 = test.txt, 4 = subdir/
    # Group 1 (if exists): inode 17 = nested.txt (global inode num)
    # Inodes are numbered globally: group N has inodes N*inodes_per_group+1 ..

    root_inode_num = 2
    test_inode_num = 3
    subdir_inode_num = 4
    link_inode_num = 5
    test_content = b'Hello from ext4!\n'
    nested_content = b'ext4 subdir works!\n'
    link_target = b'test.txt'

    # Data block assignments
    root_data_block = alloc_data_block(0)       # group 0
    test_data_block = alloc_data_block(0)       # group 0
    subdir_data_block = alloc_data_block(0)     # group 0

    if num_groups > 1:
        # Place nested.txt in group 1 to test cross-group lookups
        nested_data_block = alloc_data_block(1)  # group 1
        nested_inode_num = inodes_per_group + 1  # global inode 17
    else:
        nested_data_block = alloc_data_block(0)  # group 0
        nested_inode_num = 6

    # ---- Build and write inodes ----

    # Root directory inode (inode 2) — always in group 0
    root_extent_hdr = make_extent_header(1, 0)
    root_extent = make_extent(0, 1, root_data_block)
    root_inode = make_inode(0x41ED, BLOCK_SIZE, 0,
                            root_extent_hdr + root_extent)

    # test.txt inode (inode 3)
    test_extent_hdr = make_extent_header(1, 0)
    test_extent = make_extent(0, 1, test_data_block)
    test_inode = make_inode(0x81A4, len(test_content), 0,
                            test_extent_hdr + test_extent)

    # subdir/ inode (inode 4)
    subdir_extent_hdr = make_extent_header(1, 0)
    subdir_extent = make_extent(0, 1, subdir_data_block)
    subdir_inode = make_inode(0x41ED, BLOCK_SIZE, 0,
                              subdir_extent_hdr + subdir_extent)

    # subdir/nested.txt inode
    nested_extent_hdr = make_extent_header(1, 0)
    nested_extent = make_extent(0, 1, nested_data_block)
    nested_inode = make_inode(0x81A4, len(nested_content), 0,
                              nested_extent_hdr + nested_extent)

    # link.txt symlink inode (inode 5) — fast symlink: target in i_block area
    # Mode: 0xA1FF = symlink (0xA000) | rwxrwxrwx (0x01FF)
    # i_blocks_lo = 0 → fast symlink (target stored in i_block area)
    link_inode = bytearray(256)
    struct.pack_into('<H', link_inode, 0, 0xA1FF)  # i_mode = symlink + 0777
    struct.pack_into('<H', link_inode, 2, 0)         # i_uid
    struct.pack_into('<I', link_inode, 4, len(link_target))  # i_size_lo
    struct.pack_into('<I', link_inode, 28, 0)         # i_blocks_lo = 0 (fast symlink)
    # Store target in i_block area (offset 40)
    link_inode[40:40 + len(link_target)] = link_target

    # Write inodes to their respective group's inode table
    write_inode(img, root_inode, root_inode_num, inodes_per_group,
                inode_size, inode_blocks, group_layouts)
    write_inode(img, test_inode, test_inode_num, inodes_per_group,
                inode_size, inode_blocks, group_layouts)
    write_inode(img, subdir_inode, subdir_inode_num, inodes_per_group,
                inode_size, inode_blocks, group_layouts)
    write_inode(img, nested_inode, nested_inode_num, inodes_per_group,
                inode_size, inode_blocks, group_layouts)
    write_inode(img, link_inode, link_inode_num, inodes_per_group,
                inode_size, inode_blocks, group_layouts)

    # ---- Write data blocks ----

    # test.txt content
    test_block = bytearray(BLOCK_SIZE)
    test_block[:len(test_content)] = test_content
    write_block(img, test_data_block, test_block)

    # nested.txt content
    nested_block = bytearray(BLOCK_SIZE)
    nested_block[:len(nested_content)] = nested_content
    write_block(img, nested_data_block, nested_block)

    # Root directory entries
    root_dir = bytearray(BLOCK_SIZE)
    pos = 0

    dot = make_dir_entry(root_inode_num, '.', 2)
    root_dir[pos:pos + len(dot)] = dot
    pos += len(dot)

    dotdot = make_dir_entry(root_inode_num, '..', 2)
    root_dir[pos:pos + len(dotdot)] = dotdot
    pos += len(dotdot)

    test_entry = make_dir_entry(test_inode_num, 'test.txt', 1)
    root_dir[pos:pos + len(test_entry)] = test_entry
    pos += len(test_entry)

    link_entry = make_dir_entry(link_inode_num, 'link.txt', 7)  # file_type 7 = symlink
    root_dir[pos:pos + len(link_entry)] = link_entry
    pos += len(link_entry)

    remaining = BLOCK_SIZE - pos
    subdir_entry = make_dir_entry(subdir_inode_num, 'subdir', 2, rec_len=remaining)
    root_dir[pos:pos + len(subdir_entry)] = subdir_entry

    write_block(img, root_data_block, root_dir)

    # Subdir directory entries
    subdir_dir = bytearray(BLOCK_SIZE)
    pos = 0

    dot = make_dir_entry(subdir_inode_num, '.', 2)
    subdir_dir[pos:pos + len(dot)] = dot
    pos += len(dot)

    dotdot = make_dir_entry(root_inode_num, '..', 2)
    subdir_dir[pos:pos + len(dotdot)] = dotdot
    pos += len(dotdot)

    remaining = BLOCK_SIZE - pos
    nested_entry = make_dir_entry(nested_inode_num, 'nested.txt', 1, rec_len=remaining)
    subdir_dir[pos:pos + len(nested_entry)] = nested_entry

    write_block(img, subdir_data_block, subdir_dir)

    # ---- Write bitmaps for each group ----
    for g in range(num_groups):
        gl = group_layouts[g]
        group_start = gl['start']
        group_end = min((g + 1) * blocks_per_group, total_blocks)

        # Block bitmap
        bbm = bytearray(BLOCK_SIZE)
        # Mark metadata blocks as used
        for b in range(gl['data_start'] - group_start):
            bbm[b // 8] |= (1 << (b % 8))
        # Mark allocated data blocks as used
        for b in range(gl['data_start'], next_data[g]):
            bbm[(b - group_start) // 8] |= (1 << ((b - group_start) % 8))
        write_block(img, gl['bbm_block'], bbm)

        # Inode bitmap
        ibm = bytearray(BLOCK_SIZE)
        if g == 0:
            # Group 0: inodes 1-6 used (global), local indices 0-5
            # bad blocks, root, test.txt, subdir, link, nested
            used_inodes = [0, 1, 2, 3, 4, 5]
        else:
            # Group 1: inode at local index 0 used (nested.txt)
            used_inodes = [0]
        for idx in used_inodes:
            ibm[idx // 8] |= (1 << (idx % 8))
        write_block(img, gl['ibm_block'], ibm)

    # ---- Update BGD with correct free counts ----
    bgdt_updated = bytearray()
    for g in range(num_groups):
        gl = group_layouts[g]
        group_end = min((g + 1) * blocks_per_group, total_blocks)
        total_group_blocks = group_end - gl['start']
        used_blocks = next_data[g] - gl['start']
        free_blocks = total_group_blocks - used_blocks

        if g == 0:
            used_inodes = 6
            used_dirs = 2
        else:
            used_inodes = 1
            used_dirs = 0

        free_inodes = inodes_per_group - used_inodes

        bgd = make_bgd(gl['inode_table'], free_blocks, free_inodes, used_dirs)
        bgdt_updated += bgd

    bgdt_padded = bytearray(BLOCK_SIZE)
    bgdt_padded[:len(bgdt_updated)] = bgdt_updated
    write_block(img, bgdt_block, bgdt_padded)

    # ---- Write image ----
    with open(output_path, 'wb') as f:
        f.write(img)

    print(f"Created {output_path}: {size_mb}MB, {total_blocks} blocks, "
          f"block_size={BLOCK_SIZE}, groups={num_groups}")
    print(f"  Superblock at block {group_layouts[0]['start'] + first_data_block}")
    print(f"  BGD at block {bgdt_block}")
    for g in range(num_groups):
        gl = group_layouts[g]
        print(f"  Group {g}: inode_table={gl['inode_table']}, "
              f"data_start={gl['data_start']}, "
              f"bbm={gl['bbm_block']}, ibm={gl['ibm_block']}")
    print(f"  root dir (inode {root_inode_num}) data at block {root_data_block}")
    print(f"  test.txt (inode {test_inode_num}, {len(test_content)} bytes) "
          f"at block {test_data_block}")
    print(f"  subdir/ (inode {subdir_inode_num}) data at block {subdir_data_block}")
    print(f"  subdir/nested.txt (inode {nested_inode_num}, "
          f"{len(nested_content)} bytes) at block {nested_data_block}")


if __name__ == '__main__':
    output = sys.argv[1] if len(sys.argv) > 1 else 'build-meson/ext4.img'
    size = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    create_ext4_image(output, size)
