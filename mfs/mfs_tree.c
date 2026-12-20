/* mfs/mfs_tree.c - 统一主树（B* 树，变长条目，写时复制） */
#include "mfs_int.h"
#include <stdint.h>

static int key_cmp(const struct mfs_key* a, const struct mfs_key* b) {
    if (a->ino != b->ino) return a->ino < b->ino ? -1 : 1;
    if (a->type != b->type) return a->type < b->type ? -1 : 1;
    if (a->offset != b->offset) return a->offset < b->offset ? -1 : 1;
    return 0;
}

static void node_fix_crc(uint8_t* blk) {
    struct mfs_node_hdr* h = (struct mfs_node_hdr*)blk;
    h->crc32 = 0;
    h->crc32 = mfs_crc32(blk, MFS_BLOCK_SIZE);
}

/* ---------- 叶子页：初始化 / 插入 / 删除 / 查找 / 校验 ---------- */
void mfs_leaf_init(uint8_t* blk) {
    memset(blk, 0, MFS_BLOCK_SIZE);
    struct mfs_node_hdr* h = (struct mfs_node_hdr*)blk;
    h->magic = MFS_NODE_MAGIC;
    h->level = 0;
    h->nitems = 0;
    h->free_end = MFS_BLOCK_SIZE;
    node_fix_crc(blk);
}

/* 返回 0 成功，-MFS_EEXIST 键已存在，-1 放不下（需分裂） */
int mfs_leaf_insert(uint8_t* blk, const struct mfs_key* k, const void* body, uint32_t blen) {
    struct mfs_node_hdr* h = (struct mfs_node_hdr*)blk;
    if (h->magic != MFS_NODE_MAGIC || h->level != 0) return -MFS_EUCLEAN;

    struct mfs_item_hdr* items = (struct mfs_item_hdr*)(blk + 16);
    uint32_t n = h->nitems, idx = 0;
    while (idx < n && key_cmp(&items[idx].key, k) < 0) idx++;
    if (idx < n && key_cmp(&items[idx].key, k) == 0) return -MFS_EEXIST;

    uint32_t hdr_bytes = 16 + 16u * (n + 1);
    uint32_t body_bytes = MFS_BLOCK_SIZE - h->free_end + blen;
    if (hdr_bytes + body_bytes > MFS_BLOCK_SIZE) return -1; /* 需分裂 */

    uint16_t body_off = (uint16_t)(h->free_end - blen);
    memcpy(blk + body_off, body, blen);
    memmove(&items[idx + 1], &items[idx], (n - idx) * sizeof(struct mfs_item_hdr));
    items[idx].key = *k;
    items[idx].body_off = body_off;
    items[idx].body_len = (uint16_t)blen;
    h->nitems = (uint16_t)(n + 1);
    h->free_end = body_off;
    node_fix_crc(blk);
    return 0;
}

unsigned int mfs_leaf_used(const unsigned char* blk) {
    const struct mfs_node_hdr* h = (const struct mfs_node_hdr*)blk;
    if (h->magic != MFS_NODE_MAGIC) return MFS_BLOCK_SIZE + 1u;
    if (h->level == 0)
        return 16u + 16u * h->nitems + (MFS_BLOCK_SIZE - h->free_end);
    return 16u + 16u * h->nitems;
}

/* 更新已存在键，或严格插入新键。空间不足时返回 -1，调用方仍持有原块副本。 */
int mfs_leaf_upsert(unsigned char* blk, const struct mfs_key* k,
                    const void* body, unsigned int blen) {
    struct mfs_node_hdr* h = (struct mfs_node_hdr*)blk;
    struct mfs_item_hdr* items = (struct mfs_item_hdr*)(blk + 16);
    unsigned int i;
    if (h->magic != MFS_NODE_MAGIC || h->level != 0) return -MFS_EUCLEAN;
    for (i = 0; i < h->nitems; i++) {
        if (key_cmp(&items[i].key, k) == 0) {
            int r = mfs_leaf_delete(blk, k);
            if (r) return r;
            return mfs_leaf_insert(blk, k, body, blen);
        }
    }
    return mfs_leaf_insert(blk, k, body, blen);
}

int mfs_leaf_delete(uint8_t* blk, const struct mfs_key* k) {
    struct mfs_node_hdr* h = (struct mfs_node_hdr*)blk;
    struct mfs_item_hdr* items;
    uint8_t tmp[MFS_BLOCK_SIZE];
    uint32_t n, idx = 0, i;
    if (h->magic != MFS_NODE_MAGIC || h->level != 0 || h->nitems > 255)
        return -MFS_EUCLEAN;
    items = (struct mfs_item_hdr*)(blk + 16);
    n = h->nitems;
    while (idx < n && key_cmp(&items[idx].key, k) < 0) idx++;
    if (idx >= n || key_cmp(&items[idx].key, k) != 0) return -MFS_ENOENT;

    /* 从原页重建到独立页，禁止同页压实覆盖尚未复制的条目体。 */
    mfs_leaf_init(tmp);
    for (i = 0; i < n; i++) {
        int r;
        if (i == idx) continue;
        if (items[i].body_off < 16u + 16u * n ||
            (uint32_t)items[i].body_off + items[i].body_len > MFS_BLOCK_SIZE)
            return -MFS_EUCLEAN;
        r = mfs_leaf_insert(tmp, &items[i].key, blk + items[i].body_off, items[i].body_len);
        if (r) return -MFS_EUCLEAN;
    }
    memcpy(blk, tmp, MFS_BLOCK_SIZE);
    return 0;
}

int mfs_leaf_get(const uint8_t* blk, const struct mfs_key* k, void* body, uint32_t* blen) {
    const struct mfs_node_hdr* h = (const struct mfs_node_hdr*)blk;
    if (h->magic != MFS_NODE_MAGIC || h->level != 0) return -MFS_EUCLEAN;

    const struct mfs_item_hdr* items;
    if (mfs_leaf_check(blk)) return -MFS_EUCLEAN;
    items = (const struct mfs_item_hdr*)(blk + 16);
    for (uint32_t i = 0; i < h->nitems; i++)
        if (key_cmp(&items[i].key, k) == 0) {
            if (*blen < items[i].body_len) return -MFS_EINVAL;
            memcpy(body, blk + items[i].body_off, items[i].body_len);
            *blen = items[i].body_len;
            return 0;
        }
    return -MFS_ENOENT;
}

/* Test 12：叶子页布局校验 */
int mfs_leaf_check(const uint8_t* blk) {
    const struct mfs_node_hdr* h = (const struct mfs_node_hdr*)blk;
    if (h->magic != MFS_NODE_MAGIC || h->level != 0) return -MFS_EUCLEAN;

    uint32_t save = h->crc32;
    if (h->nitems > 255 || h->free_end > MFS_BLOCK_SIZE) return -MFS_EUCLEAN;
    ((struct mfs_node_hdr*)blk)->crc32 = 0;
    if (mfs_crc32(blk, MFS_BLOCK_SIZE) != save) {
        ((struct mfs_node_hdr*)blk)->crc32 = save;
        return -MFS_EUCLEAN;
    }
    ((struct mfs_node_hdr*)blk)->crc32 = save;

    const struct mfs_item_hdr* items = (const struct mfs_item_hdr*)(blk + 16);
    uint32_t used = 16 + 16u * h->nitems;
    uint16_t min_off = MFS_BLOCK_SIZE;

    for (uint32_t i = 0; i < h->nitems; i++) {
        uint32_t j, end;
        if (i && key_cmp(&items[i - 1].key, &items[i].key) >= 0) return -MFS_EUCLEAN;
        end = (uint32_t)items[i].body_off + items[i].body_len;
        if (end > MFS_BLOCK_SIZE) return -MFS_EUCLEAN;
        if (items[i].body_off < 16 + 16u * h->nitems) return -MFS_EUCLEAN;
        if (items[i].body_off < min_off) min_off = items[i].body_off;
        for (j = 0; j < i; j++) {
            uint32_t other_end = (uint32_t)items[j].body_off + items[j].body_len;
            if (items[i].body_len && items[j].body_len &&
                items[i].body_off < other_end && items[j].body_off < end)
                return -MFS_EUCLEAN;
        }
        used += items[i].body_len;
    }
    if (used > MFS_BLOCK_SIZE) return -MFS_EUCLEAN;
    if (h->nitems && h->free_end != min_off) return -MFS_EUCLEAN;
    if (!h->nitems && h->free_end != MFS_BLOCK_SIZE) return -MFS_EUCLEAN;
    return 0;
}

/* ---------- 内部节点工具 ---------- */
static uint32_t node_new(const uint8_t* content) {
    uint32_t l = mfs_alloc_logical();
    if (l) mfs_dirty_put(l, content);
    return l;
}

static struct mfs_key block_min_key(const uint8_t* blk) {
    const struct mfs_node_hdr* h = (const struct mfs_node_hdr*)blk;
    if (h->level == 0)
        return ((const struct mfs_item_hdr*)(blk + 16))[0].key;
    return ((const struct mfs_internal_ent*)(blk + 16))[0].key;
}

/* ---------- 树查找（只读） ---------- */
int mfs_tree_get(uint32_t root, const struct mfs_key* k, void* body, uint32_t* blen) {
    uint8_t buf[MFS_BLOCK_SIZE];
    uint32_t l = root;
    unsigned int depth;
    for (depth = 0; depth < 64; depth++) {
        int r = mfs_read_logical(l, buf);
        struct mfs_node_hdr* h;
        struct mfs_internal_ent* ents;
        uint32_t i;
        if (r) return r;
        h = (struct mfs_node_hdr*)buf;
        if (h->level == 0) {
            r = mfs_leaf_get(buf, k, body, blen);
            if (r == -MFS_EUCLEAN && G.mounted) G.degraded_ro = 1;
            return r;
        }
        if (h->level > 64 || !h->nitems || h->nitems > 255) {
            if (G.mounted) G.degraded_ro = 1;
            return -MFS_EUCLEAN;
        }
        ents = (struct mfs_internal_ent*)(buf + 16);
        i = h->nitems;
        while (i > 0 && key_cmp(&ents[i - 1].key, k) > 0) i--;
        if (i == 0) i = 1; /* 小于首键时仍下降最左孩子 */
        l = ents[i - 1].child;
    }
    return -MFS_EUCLEAN;
}

/* ---------- 范围扫描（用于 readdir、遍历 inode 条目、GC 标记） ---------- */
static int range_rec(uint32_t l, uint32_t ino, uint32_t type,
                     uint32_t lo, uint32_t hi, mfs_iter_cb cb, void* ctx) {
    uint8_t buf[MFS_BLOCK_SIZE];
    int r = mfs_read_logical(l, buf);
    if (r) return r;
    struct mfs_node_hdr* h = (struct mfs_node_hdr*)buf;
    if (h->level == 0) {
        struct mfs_item_hdr* items = (struct mfs_item_hdr*)(buf + 16);
        r = mfs_leaf_check(buf);
        if (r) { if (G.mounted) G.degraded_ro = 1; return r; }
        for (uint32_t i = 0; i < h->nitems; i++) {
            const struct mfs_key* k = &items[i].key;
            if (k->ino < ino || (k->ino == ino && k->type < type)) continue;
            if (k->ino > ino || (k->ino == ino && k->type > type)) break;
            if (k->offset < lo) continue;
            if (k->offset > hi) break;
            r = cb(k, buf + items[i].body_off, items[i].body_len, ctx);
            if (r) return r;
        }
        return 0;
    }
    struct mfs_internal_ent* ents = (struct mfs_internal_ent*)(buf + 16);
    struct mfs_key lower, upper;
    lower.ino = upper.ino = ino; lower.type = upper.type = type;
    lower.offset = lo; upper.offset = hi;
    if (h->level > 64 || !h->nitems || h->nitems > 255) return -MFS_EUCLEAN;
    for (uint32_t i = 0; i < h->nitems; i++) {
        /* 子树键范围：[ents[i].key, ents[i+1].key)。 */
        if (key_cmp(&ents[i].key, &upper) > 0) break;
        if (i + 1 < h->nitems && key_cmp(&ents[i + 1].key, &lower) <= 0)
            continue;
        r = range_rec(ents[i].child, ino, type, lo, hi, cb, ctx);
        if (r) return r;
    }
    return 0;
}

int mfs_tree_range(uint32_t root, uint32_t ino, uint32_t type,
                   uint32_t off_lo, uint32_t off_hi, mfs_iter_cb cb, void* ctx) {
    return range_rec(root, ino, type, off_lo, off_hi, cb, ctx);
}

/* ---------- 树高度（Test 1b 用） ---------- */
int mfs_tree_height(uint32_t root) {
    uint8_t buf[MFS_BLOCK_SIZE];
    if (mfs_read_logical(root, buf)) return -MFS_EIO;
    return (int)((struct mfs_node_hdr*)buf)->level + 1;
}

/* ---------- 写时复制插入/删除（内部递归） ---------- */
static int ins_rec(uint32_t l, const struct mfs_key* k, const void* body, uint32_t blen,
                   uint32_t* newl, struct mfs_key* up_key, uint32_t* up_child) {
    uint8_t buf[MFS_BLOCK_SIZE];
    int r = mfs_read_logical(l, buf);
    if (r) return r;

    struct mfs_node_hdr* h = (struct mfs_node_hdr*)buf;
    uint8_t nb[MFS_BLOCK_SIZE];
    memcpy(nb, buf, MFS_BLOCK_SIZE);

    if (h->level == 0) {
        r = mfs_leaf_upsert(nb, k, body, blen);
        if (r == -1) { /* 分裂：收集全部条目（含新条目）均分 */
            struct mfs_item_hdr* items = (struct mfs_item_hdr*)(buf + 16);
            uint32_t n = h->nitems;
            struct mfs_key* ks = malloc((n + 1) * sizeof(struct mfs_key));
            const uint8_t** bs = malloc((n + 1) * sizeof(uint8_t*));
            uint32_t* bl = malloc((n + 1) * sizeof(uint32_t));
            if (!ks || !bs || !bl) { free(ks); free(bs); free(bl); return -MFS_ENOMEM; }

            uint32_t pos = 0;
            uint32_t i;
            int inserted = 0;
            for (i = 0; i < n; i++) {
                int cmp = key_cmp(&items[i].key, k);
                if (!inserted && cmp >= 0) {
                    ks[pos] = *k; bs[pos] = body; bl[pos] = blen; pos++;
                    inserted = 1;
                    if (cmp == 0) continue; /* 同键替换，不保留旧体 */
                }
                ks[pos] = items[i].key; bs[pos] = buf + items[i].body_off;
                bl[pos] = items[i].body_len; pos++;
            }
            if (!inserted) {
                ks[pos] = *k; bs[pos] = body; bl[pos] = blen; pos++;
            }
            /* 按字节均分，而不是按条目数均分（规范 7.1）。 */
            uint32_t total = 0, accum = 0, mid = 1;
            for (i = 0; i < pos; i++) total += 16u + bl[i];
            for (i = 0; i + 1 < pos; i++) {
                accum += 16u + bl[i];
                mid = i + 1;
                if (accum * 2u >= total) break;
            }
            uint8_t b1[MFS_BLOCK_SIZE], b2[MFS_BLOCK_SIZE];
            mfs_leaf_init(b1); mfs_leaf_init(b2);
            for (i = 0; i < mid; i++) {
                if (mfs_leaf_insert(b1, &ks[i], bs[i], bl[i])) {
                    free(ks); free(bs); free(bl); return -MFS_EFBIG;
                }
            }
            for (i = mid; i < pos; i++) {
                if (mfs_leaf_insert(b2, &ks[i], bs[i], bl[i])) {
                    free(ks); free(bs); free(bl); return -MFS_EFBIG;
                }
            }
            free(ks); free(bs); free(bl);

            uint32_t l1 = node_new(b1), l2 = node_new(b2);
            if (!l1 || !l2) return -MFS_ENOMEM;

            *newl = l1;
            struct mfs_item_hdr* it2 = (struct mfs_item_hdr*)(b2 + 16);
            *up_key = it2[0].key;
            *up_child = l2;
            return 1; /* 分裂 */
        }
        if (r) return r;
        *newl = node_new(nb);
        if (!*newl) return -MFS_ENOMEM;
        return 0;
    }

    /* 内部节点：找子树 */
    struct mfs_internal_ent* ents = (struct mfs_internal_ent*)(nb + 16);
    uint32_t i = h->nitems;
    while (i > 0 && key_cmp(&ents[i - 1].key, k) > 0) i--;
    if (i == 0) i = 1;

    uint32_t cl; struct mfs_key uk; uint32_t uc;
    r = ins_rec(ents[i - 1].child, k, body, blen, &cl, &uk, &uc);
    if (r < 0) return r;
    ents[i - 1].child = cl;
    {
        uint8_t child_buf[MFS_BLOCK_SIZE];
        int rr = mfs_read_logical(cl, child_buf);
        if (rr) return rr;
        ents[i - 1].key = block_min_key(child_buf);
    }
    if (r == 0) {
        node_fix_crc(nb);
        *newl = node_new(nb);
        if (!*newl) return -MFS_ENOMEM;
        return 0;
    }

    /* 子分裂：插入 (uk, uc) */
    struct mfs_internal_ent tmp[256];
    uint32_t n = h->nitems, j = 0;
    for (uint32_t m = 0; m <= n; m++) {
        if (m == i) { tmp[j].key = uk; tmp[j].child = uc; j++; }
        if (m < n) { tmp[j] = ents[m]; j++; }
    }
    if (16 + 16u * (n + 1) <= MFS_BLOCK_SIZE) {
        memcpy(ents, tmp, (n + 1) * sizeof(struct mfs_internal_ent));
        ((struct mfs_node_hdr*)nb)->nitems = (uint16_t)(n + 1);
        node_fix_crc(nb);
        *newl = node_new(nb); if (!*newl) return -MFS_ENOMEM;
        return 0;
    }
    /* 内部分裂：均分，中间 key 上移 */
    uint32_t mid = (n + 1) / 2;
    uint8_t b1[MFS_BLOCK_SIZE], b2[MFS_BLOCK_SIZE];
    memset(b1, 0, MFS_BLOCK_SIZE); memset(b2, 0, MFS_BLOCK_SIZE);
    struct mfs_node_hdr* h1 = (struct mfs_node_hdr*)b1;
    struct mfs_node_hdr* h2 = (struct mfs_node_hdr*)b2;
    h1->magic = h2->magic = MFS_NODE_MAGIC;
    h1->level = h2->level = h->level;
    h1->nitems = (uint16_t)mid;
    h2->nitems = (uint16_t)(n + 1 - mid);
    memcpy(b1 + 16, tmp, mid * sizeof(struct mfs_internal_ent));
    memcpy(b2 + 16, tmp + mid, (n + 1 - mid) * sizeof(struct mfs_internal_ent));
    node_fix_crc(b1); node_fix_crc(b2);
    uint32_t l1 = node_new(b1), l2 = node_new(b2);
    if (!l1 || !l2) return -MFS_ENOMEM;
    *newl = l1; *up_key = tmp[mid].key; *up_child = l2;
    return 1;
}

int mfs_tree_upsert(uint32_t* root, const struct mfs_key* k, const void* body, uint32_t blen) {
    uint32_t nl; struct mfs_key uk; uint32_t uc;
    int r = ins_rec(*root, k, body, blen, &nl, &uk, &uc);
    if (r < 0) return r;
    if (r == 0) { *root = nl; return 0; }
    /* 根分裂：新根 */
    uint8_t rb[MFS_BLOCK_SIZE];
    memset(rb, 0, MFS_BLOCK_SIZE);
    struct mfs_node_hdr* h = (struct mfs_node_hdr*)rb;
    uint8_t old[MFS_BLOCK_SIZE];
    if (mfs_read_logical(*root, old)) return -MFS_EIO;
    h->magic = MFS_NODE_MAGIC;
    h->level = ((struct mfs_node_hdr*)old)->level + 1;
    h->nitems = 2;
    struct mfs_internal_ent* ents = (struct mfs_internal_ent*)(rb + 16);
    {
        uint8_t left[MFS_BLOCK_SIZE];
        int rr = mfs_read_logical(nl, left);
        if (rr) return rr;
        ents[0].key = block_min_key(left);
    }
    ents[0].child = nl;
    ents[1].key = uk; ents[1].child = uc;
    node_fix_crc(rb);
    uint32_t nr = node_new(rb);
    if (!nr) return -MFS_ENOMEM;
    *root = nr;
    return 0;
}

/* 保留草稿中的插入入口；树层 upsert 与插入共用同一条 COW 路径。 */
int mfs_tree_insert(uint32_t* root, const struct mfs_key* k,
                    const void* body, uint32_t blen) {
    return mfs_tree_upsert(root, k, body, blen);
}

int mfs_tree_root_level(unsigned int root) {
    unsigned char buf[MFS_BLOCK_SIZE];
    int r = mfs_read_logical(root, buf);
    if (r) return r;
    return ((struct mfs_node_hdr*)buf)->level;
}

/* ---------- 写时复制删除（内部递归） ----------
 * merged 返回“该子树已空，父节点应删除对应孩子”。非空时 min_key 为新的最小键。 */
static int del_rec(uint32_t l, const struct mfs_key* k,
                   uint32_t* newl, int* merged, struct mfs_key* min_key) {
    uint8_t buf[MFS_BLOCK_SIZE];
    uint8_t nb[MFS_BLOCK_SIZE];
    struct mfs_node_hdr* h;
    struct mfs_node_hdr* nh;
    int r = mfs_read_logical(l, buf);
    if (r) return r;
    memcpy(nb, buf, MFS_BLOCK_SIZE);
    h = (struct mfs_node_hdr*)buf;
    nh = (struct mfs_node_hdr*)nb;
    if (h->magic != MFS_NODE_MAGIC) return -MFS_EUCLEAN;

    if (h->level == 0) {
        r = mfs_leaf_delete(nb, k);
        if (r) return r;
        *newl = node_new(nb);
        if (!*newl) return -MFS_ENOSPC;
        *merged = (nh->nitems == 0);
        if (!*merged)
            *min_key = ((struct mfs_item_hdr*)(nb + 16))[0].key;
        return 0;
    }
    if (h->nitems == 0 || h->nitems > 255) return -MFS_EUCLEAN;
    {
        struct mfs_internal_ent* ents = (struct mfs_internal_ent*)(nb + 16);
        uint32_t i = h->nitems;
        uint32_t idx, cl;
        int cm;
        struct mfs_key cmin;
        while (i > 0 && key_cmp(&ents[i - 1].key, k) > 0) i--;
        if (i == 0) i = 1;
        idx = i - 1;
        r = del_rec(ents[idx].child, k, &cl, &cm, &cmin);
        if (r) return r;
        ents[idx].child = cl;
        if (cm) {
            memmove(&ents[idx], &ents[idx + 1],
                    (nh->nitems - idx - 1) * sizeof(struct mfs_internal_ent));
            nh->nitems--;
        } else {
            uint32_t left = 0, right = 0;
            int can_merge = 0;
            ents[idx].key = cmin;
            if (nh->nitems > 1) {
                if (idx > 0) { left = idx - 1; right = idx; can_merge = 1; }
                else if (idx + 1 < nh->nitems) { left = idx; right = idx + 1; can_merge = 1; }
            }
            if (can_merge) {
                uint8_t lb[MFS_BLOCK_SIZE], rb[MFS_BLOCK_SIZE], mb[MFS_BLOCK_SIZE];
                struct mfs_node_hdr *lh, *rh, *mh;
                r = mfs_read_logical(ents[left].child, lb);
                if (r) return r;
                r = mfs_read_logical(ents[right].child, rb);
                if (r) return r;
                lh = (struct mfs_node_hdr*)lb;
                rh = (struct mfs_node_hdr*)rb;
                if (lh->magic != MFS_NODE_MAGIC || rh->magic != MFS_NODE_MAGIC ||
                    lh->level != rh->level) return -MFS_EUCLEAN;
                if (mfs_leaf_used(lb) + mfs_leaf_used(rb) - 16u <= MFS_BLOCK_SIZE) {
                    uint32_t j, ml;
                    if (lh->level == 0) {
                        struct mfs_item_hdr* li = (struct mfs_item_hdr*)(lb + 16);
                        struct mfs_item_hdr* ri = (struct mfs_item_hdr*)(rb + 16);
                        mfs_leaf_init(mb);
                        for (j = 0; j < lh->nitems; j++) {
                            r = mfs_leaf_insert(mb, &li[j].key, lb + li[j].body_off, li[j].body_len);
                            if (r) return -MFS_EUCLEAN;
                        }
                        for (j = 0; j < rh->nitems; j++) {
                            r = mfs_leaf_insert(mb, &ri[j].key, rb + ri[j].body_off, ri[j].body_len);
                            if (r) return -MFS_EUCLEAN;
                        }
                    } else {
                        memset(mb, 0, MFS_BLOCK_SIZE);
                        mh = (struct mfs_node_hdr*)mb;
                        mh->magic = MFS_NODE_MAGIC;
                        mh->level = lh->level;
                        mh->nitems = lh->nitems + rh->nitems;
                        memcpy(mb + 16, lb + 16, lh->nitems * sizeof(struct mfs_internal_ent));
                        memcpy(mb + 16 + lh->nitems * sizeof(struct mfs_internal_ent),
                               rb + 16, rh->nitems * sizeof(struct mfs_internal_ent));
                        node_fix_crc(mb);
                    }
                    ml = node_new(mb);
                    if (!ml) return -MFS_ENOSPC;
                    mh = (struct mfs_node_hdr*)mb;
                    ents[left].child = ml;
                    ents[left].key = mh->level == 0 ?
                        ((struct mfs_item_hdr*)(mb + 16))[0].key :
                        ((struct mfs_internal_ent*)(mb + 16))[0].key;
                    memmove(&ents[right], &ents[right + 1],
                            (nh->nitems - right - 1) * sizeof(struct mfs_internal_ent));
                    nh->nitems--;
                }
            }
        }
        node_fix_crc(nb);
        *newl = node_new(nb);
        if (!*newl) return -MFS_ENOSPC;
        *merged = (nh->nitems == 0);
        if (!*merged) *min_key = ents[0].key;
        return 0;
    }
}

int mfs_tree_delete(uint32_t* root, const struct mfs_key* k) {
    uint32_t nl;
    int m, steps;
    struct mfs_key mk;
    uint8_t buf[MFS_BLOCK_SIZE];
    int r = del_rec(*root, k, &nl, &m, &mk);
    if (r) return r;
    *root = nl;
    for (steps = 0; steps < 64; steps++) {
        struct mfs_node_hdr* h;
        r = mfs_read_logical(*root, buf);
        if (r) return r;
        h = (struct mfs_node_hdr*)buf;
        if (h->level == 0) return 0;
        if (h->nitems == 1) {
            *root = ((struct mfs_internal_ent*)(buf + 16))[0].child;
            continue;
        }
        if (h->nitems == 0) {
            mfs_leaf_init(buf);
            nl = node_new(buf);
            if (!nl) return -MFS_ENOSPC;
            *root = nl;
        }
        return 0;
    }
    return -MFS_EUCLEAN;
}

struct del_all_ctx { struct mfs_key* keys; unsigned int n, cap; };
static int del_all_cb(const struct mfs_key* k, const void* body,
                      unsigned int blen, void* vctx) {
    struct del_all_ctx* ctx = (struct del_all_ctx*)vctx;
    (void)body; (void)blen;
    if (ctx->n == ctx->cap) {
        unsigned int nc = ctx->cap ? ctx->cap * 2u : 16u;
        struct mfs_key* p = (struct mfs_key*)realloc(ctx->keys, nc * sizeof(struct mfs_key));
        if (!p) return -MFS_ENOMEM;
        ctx->keys = p; ctx->cap = nc;
    }
    ctx->keys[ctx->n++] = *k;
    return 0;
}
int mfs_tree_delete_all(unsigned int* root, unsigned int ino) {
    struct del_all_ctx ctx;
    unsigned int i, t;
    int r = 0;
    memset(&ctx, 0, sizeof(ctx));
    for (t = MFS_T_STAT; t <= MFS_T_INDIRECT && !r; t++)
        r = mfs_tree_range(*root, ino, t, 0, 0xFFFFFFFFu, del_all_cb, &ctx);
    for (i = 0; i < ctx.n && !r; i++) r = mfs_tree_delete(root, &ctx.keys[i]);
    free(ctx.keys);
    return r;
}

/* ---------- GC 标记：遍历树标记所有逻辑块 ---------- */
static int mark_rec(uint32_t l, uint8_t* lmark) {
    if (l == 0 || l >= MFS_MAX_LOGICAL) return -MFS_EUCLEAN;
    if (lmark[l]) return 0;
    lmark[l] = 1;

    uint8_t buf[MFS_BLOCK_SIZE];
    int r = mfs_read_logical(l, buf);
    if (r) return r;
    struct mfs_node_hdr* h = (struct mfs_node_hdr*)buf;
    if (h->magic != MFS_NODE_MAGIC) return -MFS_EUCLEAN;
    if (h->level == 0) {
        struct mfs_item_hdr* items = (struct mfs_item_hdr*)(buf + 16);
        uint32_t i, j;
        if (mfs_leaf_check(buf)) return -MFS_EUCLEAN;
        for (i = 0; i < h->nitems; i++) {
            if (items[i].key.type == MFS_T_INDIRECT) {
                const uint32_t* ptrs;
                if (items[i].body_len != MFS_IND_PTRS * sizeof(uint32_t)) return -MFS_EUCLEAN;
                ptrs = (const uint32_t*)(buf + items[i].body_off);
                for (j = 0; j < MFS_IND_PTRS; j++) {
                    uint32_t data_l = ptrs[j];
                    if (data_l) {
                        if (data_l >= MFS_MAX_LOGICAL) return -MFS_EUCLEAN;
                        lmark[data_l] = 1;
                    }
                }
            }
        }
        return 0;
    }
    struct mfs_internal_ent* ents = (struct mfs_internal_ent*)(buf + 16);
    for (uint32_t i = 0; i < h->nitems; i++) {
        r = mark_rec(ents[i].child, lmark);
        if (r) return r;
    }
    return 0;
}

int mfs_tree_mark(uint32_t root, uint8_t* lmark) {
    return mark_rec(root, lmark);
}

/* ---------- fsck 树校验 ---------- */
static int validate_rec(uint32_t l, uint8_t* lmark, uint32_t parent_min_ino, uint32_t parent_min_type, uint32_t parent_min_off) {
    if (l == 0 || l >= MFS_MAX_LOGICAL) return -MFS_EUCLEAN;
    if (lmark[l]) return -MFS_EUCLEAN; /* 重复引用 */
    lmark[l] = 1;

    uint8_t buf[MFS_BLOCK_SIZE];
    int r = mfs_read_logical(l, buf);
    if (r) return r;
    struct mfs_node_hdr* h = (struct mfs_node_hdr*)buf;
    if (h->magic != MFS_NODE_MAGIC) return -MFS_EUCLEAN;

    if (h->level == 0) {
        struct mfs_item_hdr* items;
        struct mfs_key kmin;
        if (mfs_leaf_check(buf)) return -MFS_EUCLEAN;
        items = (struct mfs_item_hdr*)(buf + 16);
        kmin.ino = parent_min_ino;
        kmin.type = parent_min_type;
        kmin.offset = parent_min_off;
        if (h->nitems && key_cmp(&items[0].key, &kmin) < 0)
            return -MFS_EUCLEAN;
        return 0;
    }
    struct mfs_internal_ent* ents = (struct mfs_internal_ent*)(buf + 16);
    for (uint32_t i = 0; i < h->nitems; i++) {
        if (i && key_cmp(&ents[i - 1].key, &ents[i].key) >= 0) return -MFS_EUCLEAN;
        r = validate_rec(ents[i].child, lmark, ents[i].key.ino, ents[i].key.type, ents[i].key.offset);
        if (r) return r;
    }
    return 0;
}

int mfs_tree_validate(uint32_t root) {
    uint8_t* lmark = calloc(MFS_MAX_LOGICAL, 1);
    if (!lmark) return -MFS_ENOMEM;
    int r = validate_rec(root, lmark, 0, 0, 0);
    free(lmark);
    return r;
}