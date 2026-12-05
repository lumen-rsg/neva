#!/usr/bin/env python3
"""
Create a nevfs (Neva Filesystem) disk image.

Usage: python3 tools/mknevfs.py <output.img> <size_mb> [--populate <dir>]

Creates a nevfs image with:
  - Superblock at block 1
  - Block group descriptors at block 2+
  - Block/inode bitmaps per group
  - Inode tables per group
  - Root directory (inode 2)

Optional: --populate <dir> copies files from the given host directory.
"""
import struct
import sys
import os

BLOCK_SIZE = 512
NEVFS_BLOCK_SIZE = 4096
NEVFS_MAGIC = 0x4E564653
NEVFS_VERSION = 1
NEVFS_INODE_SIZE = 128
NEVFS_BLOCKS_PER_GROUP = 8192
NEVFS_INODES_PER_GROUP = 2048
NEVFS_ROOT_INO = 2
NEVFS_JOURNAL_BLOCKS = 16
SECTORS_PER_BLOCK = NEVFS_BLOCK_SIZE // BLOCK_SIZE
NEVFS_UUID = bytes.fromhex('4e657661465300000000000000000001')
NEVFS_BUILD_TIME = int(os.environ.get('SOURCE_DATE_EPOCH', '0'))

# Mode bits
S_IFREG = 0x8000
S_IFDIR = 0x4000
S_IRUSR = 0x0100
S_IWUSR = 0x0080
S_IXUSR = 0x0040
S_IRGRP = 0x0020
S_IXGRP = 0x0008
S_IROTH = 0x0004


def le16(v):
    return struct.pack('<H', v & 0xFFFF)

def le32(v):
    return struct.pack('<I', v & 0xFFFFFFFF)

def le64(v):
    return struct.pack('<Q', v & 0xFFFFFFFFFFFFFFFF)


def pack_superblock(blocks_count, inodes_count, first_data_block, num_groups):
    sb = bytearray(256)
    off = 0
    struct.pack_into('<I', sb, off, NEVFS_MAGIC); off += 4       # s_magic
    struct.pack_into('<I', sb, off, NEVFS_VERSION); off += 4     # s_version
    struct.pack_into('<I', sb, off, NEVFS_BLOCK_SIZE); off += 4  # s_block_size
    struct.pack_into('<I', sb, off, blocks_count); off += 4      # s_blocks_count
    struct.pack_into('<I', sb, off, inodes_count); off += 4      # s_inodes_count

    # Count free blocks/inodes (all initially free except metadata)
    # We'll fill these in after setup
    struct.pack_into('<I', sb, off, 0); off += 4                 # s_free_blocks (placeholder)
    free_blocks_off = off - 4
    struct.pack_into('<I', sb, off, 0); off += 4                 # s_free_inodes (placeholder)
    free_inodes_off = off - 4

    struct.pack_into('<I', sb, off, first_data_block); off += 4  # s_first_data_block
    struct.pack_into('<I', sb, off, NEVFS_BLOCKS_PER_GROUP); off += 4  # s_blocks_per_group
    struct.pack_into('<I', sb, off, NEVFS_INODES_PER_GROUP); off += 4  # s_inodes_per_group
    struct.pack_into('<I', sb, off, NEVFS_INODE_SIZE); off += 4  # s_inode_size
    struct.pack_into('<I', sb, off, 0); off += 4                 # s_mount_count
    # s_uuid (16 bytes)
    sb[off:off+16] = NEVFS_UUID; off += 16
    # s_volume_name (64 bytes)
    name = b'nevfs'
    sb[off:off+len(name)] = name; off += 64
    # s_create_time
    now = NEVFS_BUILD_TIME
    struct.pack_into('<Q', sb, off, now); off += 8
    # s_last_mount_time
    struct.pack_into('<Q', sb, off, now); off += 8
    # s_last_write_time
    struct.pack_into('<Q', sb, off, now); off += 8

    return sb, free_blocks_off, free_inodes_off


def pack_group_desc(block_bitmap, inode_bitmap, inode_table, free_blocks, free_inodes, used_dirs):
    bg = bytearray(32)
    struct.pack_into('<I', bg, 0, block_bitmap)
    struct.pack_into('<I', bg, 4, inode_bitmap)
    struct.pack_into('<I', bg, 8, inode_table)
    struct.pack_into('<H', bg, 12, free_blocks)
    struct.pack_into('<H', bg, 14, free_inodes)
    struct.pack_into('<H', bg, 16, used_dirs)
    return bg


def pack_inode(mode, uid, size, gid=0, links_count=1, flags=0):
    ino = bytearray(NEVFS_INODE_SIZE)
    now = NEVFS_BUILD_TIME
    struct.pack_into('<H', ino, 0, mode)
    struct.pack_into('<H', ino, 2, uid)
    struct.pack_into('<I', ino, 4, size)
    struct.pack_into('<Q', ino, 8, now)    # i_atime
    struct.pack_into('<Q', ino, 16, now)   # i_mtime
    struct.pack_into('<Q', ino, 24, now)   # i_ctime
    struct.pack_into('<H', ino, 32, gid)
    struct.pack_into('<H', ino, 34, links_count)
    # i_blocks at offset 36
    struct.pack_into('<I', ino, 36, 0)
    # i_flags at offset 40
    struct.pack_into('<I', ino, 40, flags)
    # i_block[14] at offset 44 (56 bytes)
    # i_generation at offset 100
    struct.pack_into('<I', ino, 100, 1)
    return ino


def pack_dir_entry(inode_num, name, file_type):
    name_bytes = name.encode('utf-8')
    name_len = len(name_bytes)
    rec_len = (8 + name_len + 3) & ~3  # Align to 4 bytes
    entry = bytearray(rec_len)
    struct.pack_into('<I', entry, 0, inode_num)
    struct.pack_into('<H', entry, 4, rec_len)
    entry[6] = name_len
    entry[7] = file_type
    entry[8:8+name_len] = name_bytes
    return entry


def main():
    if len(sys.argv) < 3:
        print(
            f"Usage: {sys.argv[0]} <output.img> <size_mb> "
            "[--populate <dir>] [--bin-dir <dir> --apps <list>] "
            "[--extra-app <name> <path>] [--init-manifest <path>] "
            "[--hardlink <source> <destination>] [--executable-path <path>]"
        )
        sys.exit(1)

    output_path = sys.argv[1]
    size_mb = int(sys.argv[2])
    populate_dir = None
    bin_dir = None
    apps_list = []
    extra_apps = []
    extra_libs = []
    hardlinks = []
    executable_paths = set()
    init_manifest_path = None

    if '--populate' in sys.argv:
        idx = sys.argv.index('--populate')
        if idx + 1 < len(sys.argv):
            populate_dir = sys.argv[idx + 1]

    if '--bin-dir' in sys.argv:
        idx = sys.argv.index('--bin-dir')
        if idx + 1 < len(sys.argv):
            bin_dir = sys.argv[idx + 1]

    if '--apps' in sys.argv:
        idx = sys.argv.index('--apps')
        if idx + 1 < len(sys.argv):
            apps_list = sys.argv[idx + 1].split()

    for idx, argument in enumerate(sys.argv):
        if argument == '--extra-app':
            if idx + 2 >= len(sys.argv):
                raise ValueError('--extra-app requires a name and path')
            extra_apps.append((sys.argv[idx + 1], sys.argv[idx + 2]))
        elif argument == '--extra-lib':
            if idx + 2 >= len(sys.argv):
                raise ValueError('--extra-lib requires a name and path')
            extra_libs.append((sys.argv[idx + 1], sys.argv[idx + 2]))

    for idx, argument in enumerate(sys.argv):
        if argument == '--hardlink':
            if idx + 2 >= len(sys.argv):
                raise ValueError('--hardlink requires a source and destination')
            hardlinks.append((sys.argv[idx + 1], sys.argv[idx + 2]))
        elif argument == '--executable-path':
            if idx + 1 >= len(sys.argv):
                raise ValueError('--executable-path requires a staged path')
            executable_paths.add(sys.argv[idx + 1])
    for path in [p for pair in hardlinks for p in pair] + sorted(executable_paths):
        if not path or path.startswith('/') or any(p in ('', '.', '..') for p in path.split('/')):
            raise ValueError('image paths must be canonical relative paths')

    if '--init-manifest' in sys.argv:
        idx = sys.argv.index('--init-manifest')
        if idx + 1 < len(sys.argv):
            init_manifest_path = sys.argv[idx + 1]

    journal_blocks = 80 if "--writable-tree" in sys.argv else NEVFS_JOURNAL_BLOCKS
    total_bytes = size_mb * 1024 * 1024
    total_blocks = total_bytes // NEVFS_BLOCK_SIZE
    gdt_blocks = 1
    first_data_block = 2 + gdt_blocks + journal_blocks
    usable_blocks = total_blocks - first_data_block
    if usable_blocks <= 0:
        raise ValueError("image is too small for nevfs metadata and journal")
    num_groups = (usable_blocks + NEVFS_BLOCKS_PER_GROUP - 1) // NEVFS_BLOCKS_PER_GROUP
    total_inodes = num_groups * NEVFS_INODES_PER_GROUP

    # Layout:
    # Block 0: Reserved
    # Block 1: Superblock
    # Block 2..2+gdt_blocks-1: GDT
    # Per group: block_bitmap, inode_bitmap, inode_table, data blocks
    gdt_blocks = (num_groups * 32 + NEVFS_BLOCK_SIZE - 1) // NEVFS_BLOCK_SIZE
    first_data_block = 2 + gdt_blocks + journal_blocks

    # Per-group metadata sizes
    inode_table_blocks_per_group = (
        NEVFS_INODES_PER_GROUP * NEVFS_INODE_SIZE + NEVFS_BLOCK_SIZE - 1
    ) // NEVFS_BLOCK_SIZE
    # 1 block for block bitmap, 1 for inode bitmap, inode_table_blocks for inodes
    metadata_blocks_per_group = 2 + inode_table_blocks_per_group

    # Group g starts at block: first_data_block + g * NEVFS_BLOCKS_PER_GROUP
    # Within each group: [block_bitmap(1)] [inode_bitmap(1)] [inode_table(N)] [data...]

    groups = []
    for g in range(num_groups):
        group_start = first_data_block + g * NEVFS_BLOCKS_PER_GROUP
        block_bitmap = group_start
        inode_bitmap = group_start + 1
        inode_table = group_start + 2
        data_start = group_start + metadata_blocks_per_group
        blocks_in_group = min(NEVFS_BLOCKS_PER_GROUP,
                              total_blocks - group_start)
        data_blocks = blocks_in_group - metadata_blocks_per_group
        if data_blocks <= 0:
            raise ValueError("nevfs block group is too small for its metadata")

        groups.append({
            'block_bitmap': block_bitmap,
            'inode_bitmap': inode_bitmap,
            'inode_table': inode_table,
            'data_start': data_start,
            'blocks_in_group': blocks_in_group,
            'data_blocks': data_blocks,
        })

    # Create image
    img = bytearray(total_bytes)

    # Write superblock at block 1
    sb, fb_off, fi_off = pack_superblock(total_blocks, total_inodes, first_data_block, num_groups)
    img[1 * NEVFS_BLOCK_SIZE : 1 * NEVFS_BLOCK_SIZE + 256] = sb

    # Write GDT at block 2
    gdt_data = bytearray(gdt_blocks * NEVFS_BLOCK_SIZE)
    for g in range(num_groups):
        bg = pack_group_desc(
            groups[g]['block_bitmap'],
            groups[g]['inode_bitmap'],
            groups[g]['inode_table'],
            groups[g]['data_blocks'],  # free blocks (all data blocks initially free)
            NEVFS_INODES_PER_GROUP,    # free inodes
            0                          # used dirs
        )
        gdt_data[g * 32 : (g + 1) * 32] = bg

    img[2 * NEVFS_BLOCK_SIZE : 2 * NEVFS_BLOCK_SIZE + len(gdt_data)] = gdt_data

    # Initialize block bitmaps — mark metadata blocks as used
    for g in range(num_groups):
        bmb_block = groups[g]['block_bitmap']
        bmb_off = bmb_block * NEVFS_BLOCK_SIZE

        # Mark metadata blocks as used: block_bitmap, inode_bitmap, inode_table blocks
        metadata_count = metadata_blocks_per_group
        for i in range(metadata_count):
            byte_idx = i // 8
            bit_idx = i % 8
            img[bmb_off + byte_idx] |= (1 << bit_idx)

    # Initialize inode bitmap — mark inode 0 (invalid) and inode 1 (reserved) as used
    # Actually, inode numbering is 1-based. Inode 0 is invalid, inode 1 is reserved.
    # In group 0, mark bit 0 (inode 1) and bit 1 (inode 2 = root) as used.
    imb_block = groups[0]['inode_bitmap']
    imb_off = imb_block * NEVFS_BLOCK_SIZE
    img[imb_off] |= 0x03  # bits 0 and 1 set (inodes 1 and 2)

    # Allocate a data block for root directory (in group 0)
    root_data_block = groups[0]['data_start']
    # Mark it in block bitmap
    root_bit_index = root_data_block - first_data_block  # bit within group 0
    # Actually, the bitmap bit index is relative to the group start
    root_bit_in_group = root_data_block - (first_data_block + 0 * NEVFS_BLOCKS_PER_GROUP)
    bmb_off = groups[0]['block_bitmap'] * NEVFS_BLOCK_SIZE
    byte_idx = root_bit_in_group // 8
    bit_idx = root_bit_in_group % 8
    img[bmb_off + byte_idx] |= (1 << bit_idx)

    # Create root directory entries: "." and ".."
    root_dir_block = bytearray(NEVFS_BLOCK_SIZE)
    # "." entry
    dot = pack_dir_entry(NEVFS_ROOT_INO, '.', 2)  # type=2=dir
    root_dir_block[0:len(dot)] = dot
    # ".." entry (points to root itself since root has no parent)
    dotdot = pack_dir_entry(NEVFS_ROOT_INO, '..', 2)
    dotdot_rec_len = NEVFS_BLOCK_SIZE - len(dot)  # ".." spans rest of block
    struct.pack_into('<H', dotdot, 4, dotdot_rec_len)
    # Use an equal-length slice: assigning an eight-byte header into the full
    # twelve-byte entry would shrink the directory block and the image by four.
    dotdot2 = bytearray(8)
    struct.pack_into('<I', dotdot2, 0, NEVFS_ROOT_INO)
    struct.pack_into('<H', dotdot2, 4, dotdot_rec_len)
    dotdot2[6] = 2  # name_len
    dotdot2[7] = 2  # file_type = dir
    root_dir_block[len(dot):len(dot)+8] = dotdot2
    root_dir_block[len(dot)+8] = ord('.')
    root_dir_block[len(dot)+9] = ord('.')

    # Write root directory data block
    img[root_data_block * NEVFS_BLOCK_SIZE : (root_data_block + 1) * NEVFS_BLOCK_SIZE] = root_dir_block

    # Create root inode (inode 2)
    root_inode = pack_inode(S_IFDIR | 0o755, 0, NEVFS_BLOCK_SIZE, gid=0, links_count=2)
    # Set i_block[0] to root data block
    struct.pack_into('<I', root_inode, 44, root_data_block)  # i_block[0] at offset 44
    # Set i_blocks
    struct.pack_into('<I', root_inode, 36, NEVFS_BLOCK_SIZE // 512)

    # Write root inode to inode table
    # Inode 2 is in group 0, index 1 (0-based)
    inode_table_block = groups[0]['inode_table']
    # Inode 2 offset within table: index 1 * 128 = 128 bytes
    inode_off = inode_table_block * NEVFS_BLOCK_SIZE + 1 * NEVFS_INODE_SIZE
    img[inode_off : inode_off + NEVFS_INODE_SIZE] = root_inode

    # Update GDT for group 0: used_dirs=1, free_blocks, free_inodes
    gdt_off = 2 * NEVFS_BLOCK_SIZE
    # Update bg_free_blocks (subtract metadata + root data block)
    used_blocks_g0 = metadata_blocks_per_group + 1  # +1 for root data
    free_blocks_g0 = groups[0]['data_blocks'] - 1
    free_inodes_g0 = NEVFS_INODES_PER_GROUP - 2  # minus inodes 1 and 2
    struct.pack_into('<H', img, gdt_off + 12, free_blocks_g0)
    struct.pack_into('<H', img, gdt_off + 14, free_inodes_g0)
    struct.pack_into('<H', img, gdt_off + 16, 1)  # used_dirs = 1

    # Update superblock free counts
    total_free_blocks = sum(g['data_blocks'] for g in groups) - 1  # minus root dir block
    total_free_inodes = total_inodes - 2  # minus reserved inodes
    struct.pack_into('<I', img, 1 * NEVFS_BLOCK_SIZE + fb_off, total_free_blocks)
    struct.pack_into('<I', img, 1 * NEVFS_BLOCK_SIZE + fi_off, total_free_inodes)

    # --- Helper functions for populating the filesystem ---
    # (defined unconditionally so we can pre-seed config files)

    next_ino = 3  # Start allocating from inode 3
    dir_inode_cache = {}  # dir_path -> inode number

    def get_data_block():
        for g_idx in range(num_groups):
            g = groups[g_idx]
            for bit in range(metadata_blocks_per_group, g['blocks_in_group']):
                bmb_off = g['block_bitmap'] * NEVFS_BLOCK_SIZE
                byte_idx = bit // 8
                bit_idx = bit % 8
                if not (img[bmb_off + byte_idx] & (1 << bit_idx)):
                    img[bmb_off + byte_idx] |= (1 << bit_idx)
                    # Update superblock free blocks
                    sb_off = 1 * NEVFS_BLOCK_SIZE + 20  # s_free_blocks offset
                    fb = struct.unpack_from('<I', img, sb_off)[0]
                    struct.pack_into('<I', img, sb_off, fb - 1)
                    # Update GDT free blocks
                    gdt_off = 2 * NEVFS_BLOCK_SIZE + g_idx * 32
                    fb_g = struct.unpack_from('<H', img, gdt_off + 12)[0]
                    struct.pack_into('<H', img, gdt_off + 12, fb_g - 1)
                    block_num = first_data_block + g_idx * NEVFS_BLOCKS_PER_GROUP + bit
                    return block_num
        return 0

    def alloc_inode():
        nonlocal next_ino
        ino = next_ino
        next_ino += 1
        # Mark in bitmap
        g = (ino - 1) // NEVFS_INODES_PER_GROUP
        bit = (ino - 1) % NEVFS_INODES_PER_GROUP
        imb_off = groups[g]['inode_bitmap'] * NEVFS_BLOCK_SIZE
        img[imb_off + bit // 8] |= (1 << (bit % 8))
        # Update superblock free inodes
        sb_off = 1 * NEVFS_BLOCK_SIZE + 24  # s_free_inodes offset
        fi = struct.unpack_from('<I', img, sb_off)[0]
        struct.pack_into('<I', img, sb_off, fi - 1)
        # Update GDT free inodes
        gdt_off = 2 * NEVFS_BLOCK_SIZE + g * 32
        free_inos = struct.unpack_from('<H', img, gdt_off + 14)[0]
        struct.pack_into('<H', img, gdt_off + 14, free_inos - 1)
        return ino

    def add_dir_entry(dir_ino, entry_ino, name, file_type):
        # Read directory inode
        g = (dir_ino - 1) // NEVFS_INODES_PER_GROUP
        idx = (dir_ino - 1) % NEVFS_INODES_PER_GROUP
        inode_table = groups[g]['inode_table']
        inode_off = inode_table * NEVFS_BLOCK_SIZE + idx * NEVFS_INODE_SIZE
        dir_inode = bytearray(img[inode_off : inode_off + NEVFS_INODE_SIZE])
        dir_size = struct.unpack_from('<I', dir_inode, 4)[0]

        # Read directory data block(s)
        num_dir_blocks = (dir_size + NEVFS_BLOCK_SIZE - 1) // NEVFS_BLOCK_SIZE
        dir_data = bytearray(num_dir_blocks * NEVFS_BLOCK_SIZE)
        for b in range(num_dir_blocks):
            blk_num = struct.unpack_from('<I', dir_inode, 44 + b * 4)[0]
            off_in = blk_num * NEVFS_BLOCK_SIZE
            dir_data[b * NEVFS_BLOCK_SIZE : (b + 1) * NEVFS_BLOCK_SIZE] = \
                img[off_in : off_in + NEVFS_BLOCK_SIZE]

        # Find the last entry and shrink it, add new entry
        name_bytes = name.encode('utf-8')
        rec_len = (8 + len(name_bytes) + 3) & ~3

        # Scan to find last entry
        off = 0
        inserted = False
        while off < dir_size:
            cur_rec_len = struct.unpack_from('<H', dir_data, off + 4)[0]
            cur_inode = struct.unpack_from('<I', dir_data, off)[0]
            min_rec = 8
            if cur_inode != 0:
                cur_name_len = dir_data[off + 6]
                min_rec = (8 + cur_name_len + 3) & ~3

            next_off = off + cur_rec_len
            if next_off >= dir_size or cur_rec_len == 0:
                # This is the last entry
                if cur_inode != 0 and cur_rec_len > min_rec + rec_len:
                    struct.pack_into('<H', dir_data, off + 4, min_rec)
                    new_off = off + min_rec
                    entry = pack_dir_entry(entry_ino, name, file_type)
                    new_rec_len = cur_rec_len - min_rec
                    struct.pack_into('<H', entry, 4, new_rec_len)
                    dir_data[new_off : new_off + len(entry)] = entry
                    inserted = True
                    break
                elif cur_inode == 0 and cur_rec_len >= rec_len:
                    entry = pack_dir_entry(entry_ino, name, file_type)
                    struct.pack_into('<H', entry, 4, cur_rec_len)
                    dir_data[off : off + len(entry)] = entry
                    inserted = True
                    break
                break

            off = next_off

        if not inserted:
            # Need to extend directory — allocate a new block
            new_blk = get_data_block()
            if not new_blk:
                print(f"Warning: out of blocks extending directory for {name}")
                return

            new_block_data = bytearray(NEVFS_BLOCK_SIZE)
            entry = pack_dir_entry(entry_ino, name, file_type)
            struct.pack_into('<H', entry, 4, NEVFS_BLOCK_SIZE)  # spans rest of block
            new_block_data[0:len(entry)] = entry

            # Write new block to image
            img[new_blk * NEVFS_BLOCK_SIZE : (new_blk + 1) * NEVFS_BLOCK_SIZE] = new_block_data

            # Update directory inode: add block pointer and increase size
            struct.pack_into('<I', dir_inode, 44 + num_dir_blocks * 4, new_blk)
            new_size = (num_dir_blocks + 1) * NEVFS_BLOCK_SIZE
            struct.pack_into('<I', dir_inode, 4, new_size)
            struct.pack_into('<I', dir_inode, 36,
                             (num_dir_blocks + 1) * (NEVFS_BLOCK_SIZE // 512))

            # Write back directory inode
            img[inode_off : inode_off + NEVFS_INODE_SIZE] = dir_inode
            return

        # Write back directory block(s)
        for b in range(num_dir_blocks):
            blk_num = struct.unpack_from('<I', dir_inode, 44 + b * 4)[0]
            img[blk_num * NEVFS_BLOCK_SIZE : (blk_num + 1) * NEVFS_BLOCK_SIZE] = \
                dir_data[b * NEVFS_BLOCK_SIZE : (b + 1) * NEVFS_BLOCK_SIZE]

    def write_file_to_fs(name, data, parent_ino=NEVFS_ROOT_INO, mode=0o644, uid=0, gid=0):
        ino = alloc_inode()
        file_blocks = (len(data) + NEVFS_BLOCK_SIZE - 1) // NEVFS_BLOCK_SIZE
        if file_blocks == 0:
            file_blocks = 0
        block_list = []
        for _ in range(file_blocks):
            blk = get_data_block()
            if not blk:
                print(f"Warning: out of blocks writing {name}")
                return None
            block_list.append(blk)

        # Write data blocks
        for i, blk in enumerate(block_list):
            off = blk * NEVFS_BLOCK_SIZE
            chunk = data[i * NEVFS_BLOCK_SIZE : (i + 1) * NEVFS_BLOCK_SIZE]
            img[off : off + len(chunk)] = chunk

        # Create inode
        file_mode = S_IFREG | mode
        inode = pack_inode(file_mode, uid, len(data), gid=gid, links_count=1)

        # Set block pointers with indirect block support
        # Layout: i_block[0..11] = direct, i_block[12] = single indirect,
        #         i_block[13] = double indirect, i_block[14] = triple indirect
        INDIRECT_ENTRIES = NEVFS_BLOCK_SIZE // 4  # 1024 entries per indirect block

        # Direct blocks (0..11)
        for i in range(min(12, file_blocks)):
            struct.pack_into('<I', inode, 44 + i * 4, block_list[i])

        # Single indirect block (blocks 12..1035)
        if file_blocks > 12:
            indirect_blk = get_data_block()
            if not indirect_blk:
                print(f"Warning: out of blocks for indirect pointer writing {name}")
                return None
            struct.pack_into('<I', inode, 44 + 12 * 4, indirect_blk)
            indirect_data = bytearray(NEVFS_BLOCK_SIZE)
            for i in range(12, min(12 + INDIRECT_ENTRIES, file_blocks)):
                struct.pack_into('<I', indirect_data, (i - 12) * 4, block_list[i])
            img[indirect_blk * NEVFS_BLOCK_SIZE : (indirect_blk + 1) * NEVFS_BLOCK_SIZE] = indirect_data

        # Double indirect block (blocks 1036..1049611)
        if file_blocks > 12 + INDIRECT_ENTRIES:
            dbl_indirect_blk = get_data_block()
            if not dbl_indirect_blk:
                print(f"Warning: out of blocks for double indirect writing {name}")
                return None
            struct.pack_into('<I', inode, 44 + 13 * 4, dbl_indirect_blk)
            dbl_data = bytearray(NEVFS_BLOCK_SIZE)
            remaining = file_blocks - (12 + INDIRECT_ENTRIES)
            for j in range(min(INDIRECT_ENTRIES, (remaining + INDIRECT_ENTRIES - 1) // INDIRECT_ENTRIES)):
                single_indirect_blk = get_data_block()
                if not single_indirect_blk:
                    break
                struct.pack_into('<I', dbl_data, j * 4, single_indirect_blk)
                single_data = bytearray(NEVFS_BLOCK_SIZE)
                for k in range(min(INDIRECT_ENTRIES, remaining - j * INDIRECT_ENTRIES)):
                    idx = 12 + INDIRECT_ENTRIES + j * INDIRECT_ENTRIES + k
                    if idx < file_blocks:
                        struct.pack_into('<I', single_data, k * 4, block_list[idx])
                img[single_indirect_blk * NEVFS_BLOCK_SIZE : (single_indirect_blk + 1) * NEVFS_BLOCK_SIZE] = single_data
            img[dbl_indirect_blk * NEVFS_BLOCK_SIZE : (dbl_indirect_blk + 1) * NEVFS_BLOCK_SIZE] = dbl_data

        # Count total blocks (data + metadata)
        total_blocks = file_blocks
        if file_blocks > 12: total_blocks += 1  # single indirect
        if file_blocks > 12 + INDIRECT_ENTRIES:
            total_blocks += 1 + (remaining + INDIRECT_ENTRIES - 1) // INDIRECT_ENTRIES
        struct.pack_into('<I', inode, 36, total_blocks * (NEVFS_BLOCK_SIZE // 512))

        # Write inode
        g = (ino - 1) // NEVFS_INODES_PER_GROUP
        idx = (ino - 1) % NEVFS_INODES_PER_GROUP
        inode_table = groups[g]['inode_table']
        inode_off = inode_table * NEVFS_BLOCK_SIZE + idx * NEVFS_INODE_SIZE
        img[inode_off : inode_off + NEVFS_INODE_SIZE] = inode

        # Add directory entry to parent
        add_dir_entry(parent_ino, ino, name, 1)  # type 1 = regular file

        return ino

    def write_dir_to_fs(name, parent_ino=NEVFS_ROOT_INO, mode=0o755, uid=0, gid=0):
        """Create a subdirectory with "." and ".." entries."""
        ino = alloc_inode()

        # Allocate a data block for the directory
        blk = get_data_block()
        if not blk:
            print(f"Warning: out of blocks creating directory {name}")
            return None

        # Create directory block with "." and ".."
        dir_data = bytearray(NEVFS_BLOCK_SIZE)

        # "." entry (12 bytes: 8 header + 1 name + 3 pad)
        dot = pack_dir_entry(ino, '.', 2)  # type 2 = dir
        dir_data[0:len(dot)] = dot

        # ".." entry (spans rest of block)
        dotdot = bytearray(8)
        struct.pack_into('<I', dotdot, 0, parent_ino)
        struct.pack_into('<H', dotdot, 4, NEVFS_BLOCK_SIZE - 12)
        dotdot[6] = 2  # name_len
        dotdot[7] = 2  # file_type = dir
        dir_data[12:20] = dotdot
        dir_data[20] = ord('.')
        dir_data[21] = ord('.')

        # Write directory data block
        img[blk * NEVFS_BLOCK_SIZE : (blk + 1) * NEVFS_BLOCK_SIZE] = dir_data

        # Create directory inode
        dir_mode = S_IFDIR | mode
        inode = pack_inode(dir_mode, uid, NEVFS_BLOCK_SIZE, gid=gid, links_count=2)
        struct.pack_into('<I', inode, 44, blk)  # i_block[0]
        struct.pack_into('<I', inode, 36, NEVFS_BLOCK_SIZE // 512)  # i_blocks

        # Write inode
        g = (ino - 1) // NEVFS_INODES_PER_GROUP
        idx = (ino - 1) % NEVFS_INODES_PER_GROUP
        inode_table = groups[g]['inode_table']
        inode_off = inode_table * NEVFS_BLOCK_SIZE + idx * NEVFS_INODE_SIZE
        img[inode_off : inode_off + NEVFS_INODE_SIZE] = inode

        # Add entry in parent directory
        add_dir_entry(parent_ino, ino, name, 2)  # type 2 = directory

        # Update GDT used_dirs for the group containing the parent
        parent_g = (parent_ino - 1) // NEVFS_INODES_PER_GROUP
        gdt_off = 2 * NEVFS_BLOCK_SIZE + parent_g * 32
        used_dirs = struct.unpack_from('<H', img, gdt_off + 16)[0]
        struct.pack_into('<H', img, gdt_off + 16, used_dirs + 1)

        return ino

    def ensure_dir(path):
        """Ensure a directory path exists, creating intermediate dirs as needed.
        Returns the inode number of the final directory."""
        if path in dir_inode_cache:
            return dir_inode_cache[path]

        parts = path.strip('/').split('/')
        current_ino = NEVFS_ROOT_INO
        current_path = ''

        for part in parts:
            current_path = current_path + '/' + part if current_path else part
            if current_path in dir_inode_cache:
                current_ino = dir_inode_cache[current_path]
                continue

            # Check if directory already exists in parent
            # (scan parent directory for the entry)
            found = False
            parent_g = (current_ino - 1) // NEVFS_INODES_PER_GROUP
            parent_idx = (current_ino - 1) % NEVFS_INODES_PER_GROUP
            parent_inode_table = groups[parent_g]['inode_table']
            parent_inode_off = parent_inode_table * NEVFS_BLOCK_SIZE + parent_idx * NEVFS_INODE_SIZE
            parent_inode_data = img[parent_inode_off : parent_inode_off + NEVFS_INODE_SIZE]
            parent_size = struct.unpack_from('<I', parent_inode_data, 4)[0]
            parent_blk0 = struct.unpack_from('<I', parent_inode_data, 44)[0]
            parent_dir = img[parent_blk0 * NEVFS_BLOCK_SIZE : (parent_blk0 + 1) * NEVFS_BLOCK_SIZE]

            scan = 0
            while scan < parent_size:
                rec_len = struct.unpack_from('<H', parent_dir, scan + 4)[0]
                d_ino = struct.unpack_from('<I', parent_dir, scan)[0]
                if rec_len == 0:
                    break
                if d_ino != 0:
                    nlen = parent_dir[scan + 6]
                    entry_name = parent_dir[scan + 8 : scan + 8 + nlen].decode('utf-8', errors='replace')
                    if entry_name == part:
                        current_ino = d_ino
                        found = True
                        break
                scan += rec_len

            if not found:
                current_ino = write_dir_to_fs(part, current_ino)

            dir_inode_cache[current_path] = current_ino

        return current_ino

    file_inode_cache = {}

    def write_path(path, data, mode=0o644, uid=0, gid=0):
        """Write a file at an arbitrary path, creating parent directories as needed."""
        # Split into parent path and filename
        if '/' in path:
            parent_path, fname = path.rsplit('/', 1)
            parent_ino = ensure_dir(parent_path)
        else:
            parent_ino = NEVFS_ROOT_INO
            fname = path
        inode = write_file_to_fs(fname, data, parent_ino, mode=mode, uid=uid, gid=gid)
        file_inode_cache[path] = inode
        return inode

    # --- Pre-seed default config files ---
    passwd_content = (
        b'root:x:0:0:root:/root:/bin/shell\n'
        b'session:x:1000:1000:Session User:/home/session:/bin/shell\n'
    )
    shadow_content = (
        b'root:!:0:0:99999:7:::\n'
        b'session:!:0:0:99999:7:::\n'
    )
    group_content = b'root:x:0:\nsession:x:1000:\n'

    write_path('etc/passwd', passwd_content, mode=0o644, uid=0, gid=0)
    write_path('etc/shadow', shadow_content, mode=0o600, uid=0, gid=0)
    write_path('etc/group', group_content, mode=0o644, uid=0, gid=0)
    write_path('test.txt', b'Hello from Neva!\n', mode=0o644, uid=0, gid=0)
    write_path('bin/invalid-elf', b'not an ELF image\n', mode=0o755, uid=0, gid=0)
    write_path('boot/etc/hello.txt', b'Hello from Neva!\n', mode=0o444,
               uid=0, gid=0)

    # Also create /home and /root directories
    ensure_dir('home')
    ensure_dir('root')
    ensure_dir('var/lib/shell')
    ensure_dir('var/lib/vfs-client')
    ensure_dir('var/lib/wayland')

    print("Pre-seeded /etc/passwd, /etc/shadow, /etc/group")
    print("Created /home, /root directories")

    # --- Import app binaries as /bin/<app> ---
    if bin_dir and apps_list:
        for app in apps_list:
            elf_path = os.path.join(bin_dir, app + '.elf')
            if not os.path.isfile(elf_path):
                print(f"Warning: {elf_path} not found, skipping")
                continue
            with open(elf_path, 'rb') as f:
                data = f.read()
            write_path('bin/' + app, data, mode=0o755, uid=0, gid=0)
        print(f"Imported {len(apps_list)} app binaries into /bin/")

        # Regression fixture: a valid ELF that is intentionally readable but
        # not executable. Process construction must reject it before loading.
        noexec_source = os.path.join(bin_dir, 'true.elf')
        if os.path.isfile(noexec_source):
            with open(noexec_source, 'rb') as f:
                write_path('bin/noexec-test', f.read(), mode=0o644, uid=0, gid=0)

    for app_name, app_path in extra_apps:
        if not app_name or '/' in app_name or not os.path.isfile(app_path):
            raise ValueError(f"invalid extra application: {app_name}={app_path}")
        with open(app_path, 'rb') as app_file:
            write_path('bin/' + app_name, app_file.read(),
                       mode=0o755, uid=0, gid=0)

    for lib_name, lib_path in extra_libs:
        if not lib_name or '/' in lib_name or not os.path.isfile(lib_path):
            raise ValueError(f"invalid extra library: {lib_name}={lib_path}")
        with open(lib_path, 'rb') as lib_file:
            write_path('lib/' + lib_name, lib_file.read(),
                       mode=0o755, uid=0, gid=0)

    # Write init.cfg
    write_path('etc/init.cfg', b'service compositord\nservice shell\n', mode=0o644, uid=0, gid=0)

    if init_manifest_path:
        if not os.path.isfile(init_manifest_path):
            raise ValueError(f"missing init manifest: {init_manifest_path}")
        with open(init_manifest_path, 'rb') as manifest_file:
            write_path('etc/neva/initd.manifest', manifest_file.read(),
                       mode=0o644, uid=0, gid=0)

    # Create /tmp directory
    ensure_dir('tmp')

    # --- Populate TCC runtime files ---
    # /lib/ — CRT objects and static libraries for TCC-compiled programs
    if bin_dir:
        tcc_lib_src = os.path.join(bin_dir)
        lib_files = {
            'crt1.o': 'crt0.o',           # Startup code (our crt0.S)
            'crti.o': 'silt_crti.o',       # Empty init stub
            'crtn.o': 'silt_crtn.o',       # Empty fini stub
            'libtcc1.a': 'libtcc1.a',      # TCC support library
            'libsilt.a': 'libsilt.a',      # C library (malloc, printf, etc.)
            'libneva.a': 'libneva.a',      # Syscall wrappers
            'libc.a': 'libc.a',            # Combined libsilt+libneva (TCC auto-links -lc)
        }
        lib_count = 0
        for dest_name, src_name in lib_files.items():
            src_path = os.path.join(tcc_lib_src, src_name)
            if os.path.isfile(src_path):
                with open(src_path, 'rb') as f:
                    data = f.read()
                write_path('lib/' + dest_name, data, mode=0o644, uid=0, gid=0)
                lib_count += 1
            else:
                print(f"Warning: {src_path} not found, skipping")
        print(f"Populated /lib/ with {lib_count} runtime files")

        # /include/ — Standard C headers for TCC-compiled programs
        # Copy from ports/tcc/silt-includes/ and ports/tcc/include/
        script_dir = os.path.dirname(os.path.abspath(__file__))
        project_dir = os.path.dirname(script_dir)
        silt_includes = os.path.join(project_dir, 'ports', 'tcc', 'silt-includes')
        tcc_includes = os.path.join(project_dir, 'ports', 'tcc', 'include')

        inc_count = 0

        # Copy silt-includes (Silt OS specific headers)
        if os.path.isdir(silt_includes):
            for fname in sorted(os.listdir(silt_includes)):
                fpath = os.path.join(silt_includes, fname)
                if os.path.isfile(fpath):
                    with open(fpath, 'rb') as f:
                        data = f.read()
                    write_path('include/' + fname, data, mode=0o644, uid=0, gid=0)
                    inc_count += 1
            # Copy sys/ subdirectory
            sys_dir = os.path.join(silt_includes, 'sys')
            if os.path.isdir(sys_dir):
                for fname in sorted(os.listdir(sys_dir)):
                    fpath = os.path.join(sys_dir, fname)
                    if os.path.isfile(fpath):
                        with open(fpath, 'rb') as f:
                            data = f.read()
                        write_path('include/sys/' + fname, data, mode=0o644, uid=0, gid=0)
                        inc_count += 1

        # Copy TCC's built-in freestanding headers (stdarg.h, stddef.h, stdbool.h, etc.)
        # These use TCC-specific builtins (__SIZE_TYPE__, __builtin_va_list, etc.)
        # and are required for TCC-compiled programs to work correctly.
        if os.path.isdir(tcc_includes):
            for fname in sorted(os.listdir(tcc_includes)):
                fpath = os.path.join(tcc_includes, fname)
                if os.path.isfile(fpath):
                    if fname == 'tccdefs.h':
                        # tccdefs.h is needed for TCC's built-in macros
                        pass  # include it
                    with open(fpath, 'rb') as f:
                        data = f.read()
                    write_path('include/' + fname, data, mode=0o644, uid=0, gid=0)
                    inc_count += 1

        print(f"Populated /include/ with {inc_count} header files")

    # --- Populate from host directory if specified ---
    if populate_dir and os.path.isdir(populate_dir):
        for root, dirs, files in os.walk(populate_dir):
            dirs.sort()
            files.sort()
            rel_root = os.path.relpath(root, populate_dir)
            if rel_root == '.':
                rel_root = ''

            for fname in files:
                fpath = os.path.join(root, fname)
                try:
                    with open(fpath, 'rb') as f:
                        data = f.read()
                except:
                    continue

                if rel_root:
                    full_name = rel_root + '/' + fname
                else:
                    full_name = fname

                write_path(full_name, data, mode=0o755 if full_name in executable_paths else 0o644)

    if executable_paths - file_inode_cache.keys():
        raise ValueError('executable path missing from image')
    for source, destination in hardlinks:
        if source not in file_inode_cache or destination in file_inode_cache or destination in dir_inode_cache:
            raise ValueError('hardlink requires an existing file and an unused destination')
        ino = file_inode_cache[source]
        parent, _, name = destination.rpartition('/')
        add_dir_entry(ensure_dir(parent) if parent else NEVFS_ROOT_INO, ino, name, 1)
        group = (ino - 1) // NEVFS_INODES_PER_GROUP
        index = (ino - 1) % NEVFS_INODES_PER_GROUP
        offset = groups[group]['inode_table'] * NEVFS_BLOCK_SIZE + index * NEVFS_INODE_SIZE
        links = struct.unpack_from('<H', img, offset + 34)[0]
        struct.pack_into('<H', img, offset + 34, links + 1)
        file_inode_cache[destination] = ino

    # Slice assignments must never change the declared block-device size.
    assert len(img) == size_mb * 1024 * 1024
    # Write image
    with open(output_path, 'wb') as f:
        f.write(img)

    # Read final free counts from superblock (updated by pre-seed helpers)
    sb_off = 1 * NEVFS_BLOCK_SIZE
    final_free_blocks = struct.unpack_from('<I', img, sb_off + 20)[0]
    final_free_inodes = struct.unpack_from('<I', img, sb_off + 24)[0]

    print(f"Created nevfs image: {output_path} ({size_mb}MB, {total_blocks} blocks, {num_groups} groups)")
    print(f"  Inodes: {total_inodes}")
    print(f"  First data block: {first_data_block}")
    print(f"  Free blocks: {final_free_blocks}")
    print(f"  Free inodes: {final_free_inodes}")


if __name__ == '__main__':
    main()
