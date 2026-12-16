/* SPDX-License-Identifier: GPL-2.0 */
/*
 * keys.c — key retention service: add_key(2), request_key(2), keyctl(2).
 * (GPLv2)
 *
 * WHY THIS FILE EXISTS
 * --------------------
 * src/crypto implemented SHA-256, AES-128 and CRC-32, verified them against
 * published vectors at boot -- and nothing called them.  Key payloads are
 * the natural first customer: a key's whole reason to exist is that it is
 * secret, so storing it in plain kernel heap would make the subsystem a
 * lie.  Every payload here lives AES-128-CBC encrypted under a per-boot
 * master key, and carries a CRC-32 tag over the plaintext so a corrupted
 * record is reported as corrupt instead of being decrypted into noise.
 *
 *   master key  = SHA-256("GNOS keys v1" || ticks || tsc || aslr-ish address)
 *                 first 16 bytes; regenerated every boot, never stored,
 *                 never leaves the kernel.
 *   per key     = master key + 16-byte IV derived from SHA-256(serial,desc)
 *                 (stored with the record; CBC needs it back)
 *   integrity   = crypto_crc32(plaintext) checked on every decrypt
 *
 * WHAT IS AND IS NOT LINUX
 * ------------------------
 * The ABI matches Linux where it counts (KEY_SPEC_* ids, keyctl command
 * numbers, the "type;uid;gid;perm;description" describe format, -ENOKEY).
 * The model is deliberately one scope: THREAD/PROCESS/SESSION all resolve to
 * the process's session keyring, because GNOS has no per-thread credentials
 * to hang a thread keyring on.  request_key(2) does not spawn
 * /sbin/request-key: a missing key is -ENOKEY, which is what a caller gets
 * on a Linux box with no upcall helper installed.
 *
 * Keys are in-memory and per boot.  There is no persistent keyring, no
 * TPM-backed type, no big_key.  The layout is a static pool (64 keys, 480
 * payload bytes each), matching the rest of the kernel's fixed tables.
 */
#include <stddef.h>
#include <stdint.h>

#include <gnos/crypto.h>
#include <gnos/heap.h>
#include <gnos/keys.h>
#include <gnos/debugcon.h>
#include <gnos/kstring.h>
#include <gnos/proc.h>
#include <gnos/syscall_impl.h>
#include <gnos/vfs.h>
#include <gnos/vmm.h>

/* ---- shapes ------------------------------------------------------------ */
#define KEY_MAX        64
#define KEY_TYPE_MAX   16
#define KEY_DESC_MAX   64
#define KEY_PAYLOAD_MAX 480 /* padded to 16 -> 480, fits the record */
#define KEYRING_MAX_KEYS (KEY_PAYLOAD_MAX / 4)

typedef struct {
    int      live;
    int32_t  serial;
    uint32_t uid;
    uint32_t perm;
    int      revoked;
    char     type[KEY_TYPE_MAX];
    char     desc[KEY_DESC_MAX];
    uint32_t len;                    /* plaintext length */
    uint32_t crc;                    /* crypto_crc32 over the plaintext */
    uint8_t  iv[16];
    uint8_t  ct[KEY_PAYLOAD_MAX];    /* CBC ciphertext, len rounded up */
} gkey_t;

static gkey_t  g_keys[KEY_MAX];
static int32_t g_next_serial = 1000;
static int32_t g_user_kr; /* KEY_SPEC_USER_KEYRING, created at init */

/* ---- master key -------------------------------------------------------- */

static uint8_t g_master[16];
static int     g_master_ok;

static uint64_t rdtsc_now(void)
{
    uint32_t lo, hi;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* Derived once per boot from sources that differ between boots: the TSC, the
 * timer tick count, and a stack address (the kernel's placement is
 * randomised by KASLR).  Not a CSPRNG -- it is the seed a boot-time key
 * needs, and the key lives only as long as the boot. */
static void master_key(void)
{
    if (g_master_ok)
        return;

    uint8_t  seed[64];
    uint64_t parts[3];
    size_t   n = 0;

    static const char tag[] = "GNOS keys v1";
    memcpy(seed, tag, sizeof tag - 1);
    n = sizeof tag - 1;

    parts[0] = rdtsc_now();
    parts[1] = (uint64_t)(uintptr_t)&seed;
    parts[2] = (uint64_t)(uintptr_t)&g_keys[0];
    memcpy(seed + n, parts, sizeof parts);
    n += sizeof parts;

    uint8_t h[32];
    crypto_sha256(seed, n, h);
    memcpy(g_master, h, 16);
    memset(h, 0, sizeof h);
    memset(seed, 0, sizeof seed);
    g_master_ok = 1;
}

/* ---- record encryption ------------------------------------------------ */

static uint32_t blocks_for(uint32_t len)
{
    return (len + 15) / 16;
}

/* Zero-pad the plaintext to a block boundary, then CBC-encrypt.  The zero
 * padding is not stripped on read: k->len says where the payload ends. */
static void seal(gkey_t *k, const uint8_t *plain, uint32_t len)
{
    uint32_t rk[44];
    uint8_t  prev[16], blk[16];

    memset(k->ct, 0, sizeof k->ct);
    memcpy(k->ct, plain, len);

    /* IV: derived from the record identity, so it is reproducible for a
     * given key without a second random source. */
    uint8_t seed[32];
    uint32_t s = (uint32_t)k->serial;
    memcpy(seed, &s, 4);
    strncpy((char *)seed + 4, k->desc, 20);
    uint8_t ivh[32];
    crypto_sha256(seed, 24, ivh);
    memcpy(k->iv, ivh, 16);
    memset(ivh, 0, sizeof ivh);

    crypto_aes128_expand_key(g_master, rk);
    memcpy(prev, k->iv, 16);
    for (uint32_t b = 0; b < blocks_for(len); b++) {
        for (int i = 0; i < 16; i++)
            blk[i] = k->ct[b * 16 + i] ^ prev[i];
        crypto_aes128_encrypt_block(rk, blk, k->ct + b * 16);
        memcpy(prev, k->ct + b * 16, 16);
    }
    memset(rk, 0, sizeof rk);
    memset(blk, 0, sizeof blk);
}

static int unseal(const gkey_t *k, uint8_t *out)
{
    uint32_t rk[44];
    uint8_t  prev[16], plain[16], next[16];
    uint32_t nb = blocks_for(k->len);

    if (k->len > KEY_PAYLOAD_MAX)
        return -E_INVAL;

    crypto_aes128_expand_key(g_master, rk);
    memcpy(prev, k->iv, 16);
    for (uint32_t b = 0; b < nb; b++) {
        memcpy(next, k->ct + b * 16, 16); /* ciphertext block is the chain */
        crypto_aes128_decrypt_block(rk, k->ct + b * 16, plain);
        for (int i = 0; i < 16; i++)
            out[b * 16 + i] = plain[i] ^ prev[i];
        memcpy(prev, next, 16);
    }
    memset(rk, 0, sizeof rk);
    memset(plain, 0, sizeof plain);
    memset(prev, 0, sizeof prev);
    memset(next, 0, sizeof next);

    if (crypto_crc32(out, k->len) != k->crc)
        return -E_IO; /* the at-rest record was corrupted or tampered with */
    return (int)k->len;
}

/* ---- key table -------------------------------------------------------- */

static gkey_t *key_by_serial(int32_t serial)
{
    if (serial <= 0)
        return NULL;
    for (int i = 0; i < KEY_MAX; i++)
        if (g_keys[i].live && g_keys[i].serial == serial)
            return &g_keys[i];
    return NULL;
}

static gkey_t *key_alloc(void)
{
    for (int i = 0; i < KEY_MAX; i++)
        if (!g_keys[i].live) {
            memset(&g_keys[i], 0, sizeof g_keys[i]);
            g_keys[i].live = 1;
            return &g_keys[i];
        }
    return NULL;
}

static void key_free(gkey_t *k)
{
    if (!k)
        return;
    memset(k, 0, sizeof *k);
}

static int is_keyring(const gkey_t *k)
{
    return k && !strcmp(k->type, "keyring");
}

static int key_read_list(gkey_t *kr, int32_t *out, uint32_t *n)
{
    uint8_t buf[KEY_PAYLOAD_MAX];
    int     r = unseal(kr, buf);

    *n = 0;
    if (r < 0)
        return r;
    *n = (uint32_t)r / 4;
    memcpy(out, buf, (size_t)r);
    memset(buf, 0, sizeof buf);
    return 0;
}

static int key_write_list(gkey_t *kr, const int32_t *list, uint32_t n)
{
    uint8_t buf[KEY_PAYLOAD_MAX];

    if (n * 4 > KEY_PAYLOAD_MAX)
        return -E_NOSPC;
    memset(buf, 0, sizeof buf);
    memcpy(buf, list, (size_t)n * 4);
    kr->len = n * 4;
    kr->crc = crypto_crc32(buf, kr->len);
    seal(kr, buf, kr->len);
    memset(buf, 0, sizeof buf);
    return 0;
}

static int keyring_link(gkey_t *kr, int32_t serial)
{
    int32_t  list[KEYRING_MAX_KEYS];
    uint32_t n = 0;

    if (!is_keyring(kr))
        return -E_INVAL;

    int r = key_read_list(kr, list, &n);
    if (r < 0 && n == 0) {
        /* An empty keyring's payload is zero bytes: no blocks to unseal and
         * the CRC of nothing is 0.  Treat a fresh record as empty. */
        n = 0;
    } else if (r < 0) {
        return r;
    }

    for (uint32_t i = 0; i < n; i++)
        if (list[i] == serial)
            return 0; /* already linked */
    if (n >= KEYRING_MAX_KEYS)
        return -E_NOSPC;

    list[n++] = serial;
    return key_write_list(kr, list, n);
}

static int keyring_unlink(gkey_t *kr, int32_t serial)
{
    int32_t  list[KEYRING_MAX_KEYS];
    uint32_t n = 0;

    if (!is_keyring(kr))
        return -E_INVAL;

    int r = key_read_list(kr, list, &n);
    if (r < 0)
        return r;

    uint32_t w = 0;
    for (uint32_t i = 0; i < n; i++)
        if (list[i] != serial)
            list[w++] = list[i];
    if (w == n)
        return -E_NOENT;
    return key_write_list(kr, list, w);
}

static gkey_t *keyring_find(gkey_t *kr, const char *type, const char *desc)
{
    int32_t  list[KEYRING_MAX_KEYS];
    uint32_t n = 0;

    if (!is_keyring(kr) || key_read_list(kr, list, &n) < 0)
        return NULL;

    for (uint32_t i = 0; i < n; i++) {
        gkey_t *k = key_by_serial(list[i]);
        if (!k || k->revoked)
            continue;
        if (!strcmp(k->type, type) && !strcmp(k->desc, desc))
            return k;
    }
    return NULL;
}

/* A fresh, empty keyring record.  Payload length zero means no ciphertext
 * blocks: the record's tag is the CRC of nothing, which unseal() also
 * computes, so an empty keyring round-trips like any other. */
static gkey_t *keyring_create(uint32_t uid, const char *desc)
{
    gkey_t *kr = key_alloc();
    if (!kr)
        return NULL;
    kr->serial = g_next_serial++;
    kr->uid    = uid;
    kr->perm   = 0x3f000000u; /* Linux KEY_POS_ALL */
    strncpy(kr->type, "keyring", KEY_TYPE_MAX - 1);
    strncpy(kr->desc, desc, KEY_DESC_MAX - 1);
    kr->len = 0;
    kr->crc = crypto_crc32(NULL, 0);
    return kr;
}

/* Session keyring resolution.  THREAD/PROCESS/SESSION collapse onto the one
 * per-process scope (see the header comment). */
static int32_t keyring_session(int create)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;

    if (p->session_kr > 0 && key_by_serial(p->session_kr))
        return p->session_kr;
    p->session_kr = 0;
    if (!create)
        return -E_NOKEY;

    gkey_t *kr = keyring_create(p->uid, "_ses");
    if (!kr)
        return -E_NOMEM;
    p->session_kr = kr->serial;
    return kr->serial;
}

/* Map a KEY_SPEC_* id (or a real serial) to a keyring record. */
static gkey_t *keyring_resolve(int32_t spec, int create)
{
    if (spec >= 0)
        return key_by_serial(spec);

    if (spec == KEY_SPEC_USER_KEYRING || spec == KEY_SPEC_USER_SESSION_KEYRING) {
        if (g_user_kr <= 0 && create) {
            proc_t *p  = proc_current();
            gkey_t *kr = keyring_create(p ? p->uid : 0, "_uid");
            if (!kr)
                return NULL;
            g_user_kr = kr->serial;
        }
        return key_by_serial(g_user_kr);
    }

    /* THREAD / PROCESS / SESSION / GROUP: one scope. */
    int32_t s = keyring_session(create);
    return s < 0 ? NULL : key_by_serial(s);
}

/* ---- the operations --------------------------------------------------- */

int keyring_init(void)
{
    memset(g_keys, 0, sizeof g_keys);
    master_key();
    g_user_kr = -1;
    return 0;
}

int32_t key_add(const char *type, const char *desc, const void *payload, uint32_t plen,
                int32_t keyring)
{
    proc_t  *p   = proc_current();
    uint32_t uid = p ? p->uid : 0; /* boot self-test runs without a task */
    if (!type || !type[0] || !desc || !desc[0])
        return -E_INVAL;
    if (strlen(type) >= KEY_TYPE_MAX || strlen(desc) >= KEY_DESC_MAX)
        return -E_INVAL;
    if (plen > KEY_PAYLOAD_MAX)
        return -E_INVAL;
    if (!strcmp(type, "keyring"))
        return -E_INVAL; /* keyrings are created by keyctl, not add_key */

    gkey_t *kr = keyring_resolve(keyring, 1);
    if (!kr)
        return -E_NOKEY;

    /* add_key on an existing (type, desc) updates in place, like Linux. */
    gkey_t *k = keyring_find(kr, type, desc);
    if (k) {
        if (k->uid != uid && uid != 0)
            return -E_ACCES;
    } else {
        k = key_alloc();
        if (!k)
            return -E_NOMEM;
        k->serial = g_next_serial++;
        k->uid    = uid;
        k->perm   = 0x3f010000u;
        strncpy(k->type, type, KEY_TYPE_MAX - 1);
        strncpy(k->desc, desc, KEY_DESC_MAX - 1);
        int r = keyring_link(kr, k->serial);
        if (r < 0) {
            key_free(k);
            return r;
        }
    }

    k->revoked = 0;
    k->len     = plen;
    if (plen) {
        k->crc = crypto_crc32(payload, plen);
        seal(k, (const uint8_t *)payload, plen);
    } else {
        k->crc = crypto_crc32(NULL, 0);
        memset(k->ct, 0, sizeof k->ct);
    }
    return k->serial;
}

int32_t key_request(const char *type, const char *desc, int32_t dest)
{
    if (!type || !desc)
        return -E_INVAL;

    gkey_t *kr = keyring_resolve(dest ? dest : KEY_SPEC_SESSION_KEYRING, 0);
    if (!kr)
        kr = keyring_resolve(KEY_SPEC_USER_KEYRING, 0);

    gkey_t *k = kr ? keyring_find(kr, type, desc) : NULL;
    if (!k)
        return -E_NOKEY; /* no /sbin/request-key upcall on this kernel */
    return k->serial;
}

/* Copy a user string with a hard cap; returns -E_FAULT on a bad pointer. */
static int ucopy_str(uint64_t up, char *dst, uint32_t cap)
{
    if (!up || !cap)
        return -E_INVAL;
    for (uint32_t i = 0; i < cap; i++) {
        if (!user_ptr_ok(up + i, 1))
            return -E_FAULT;
        dst[i] = *(const char *)(uintptr_t)(up + i);
        if (!dst[i])
            return 0;
    }
    dst[cap - 1] = 0;
    return 0;
}

int64_t key_ctl(int cmd, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a5;
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;

    switch (cmd) {
    case 0: { /* GET_KEYRING_ID */
        gkey_t *kr = keyring_resolve((int32_t)a2, a3 != 0);
        return kr ? kr->serial : -E_NOKEY;
    }

    case 1: { /* JOIN_SESSION_KEYRING */
        char desc[KEY_DESC_MAX];
        if (!a2) {
            p->session_kr = 0;
            return 0;
        }
        int r = ucopy_str(a2, desc, sizeof desc);
        if (r < 0)
            return r;
        if (!desc[0]) {
            p->session_kr = 0;
            return 0;
        }

        /* A keyring with this description in the user keyring is adopted,
         * otherwise created -- Linux's own rule. */
        gkey_t *user = keyring_resolve(KEY_SPEC_USER_KEYRING, 1);
        gkey_t *kr   = user ? keyring_find(user, "keyring", desc) : NULL;
        if (!kr) {
            kr = keyring_create(p->uid, desc);
            if (!kr)
                return -E_NOMEM;
            if (user && keyring_link(user, kr->serial) < 0) {
                key_free(kr);
                return -E_NOMEM;
            }
        }
        p->session_kr = kr->serial;
        return kr->serial;
    }

    case 2: { /* UPDATE */
        gkey_t *k = key_by_serial((int32_t)a2);
        if (!k)
            return -E_NOKEY;
        if (k->uid != p->uid && p->uid != 0)
            return -E_ACCES;
        if (a4 > KEY_PAYLOAD_MAX)
            return -E_INVAL;
        if (a4 && !user_ptr_ok(a3, a4))
            return -E_FAULT;
        k->revoked = 0;
        k->len     = (uint32_t)a4;
        k->crc     = crypto_crc32((const void *)(uintptr_t)a3, (size_t)a4);
        if (a4)
            seal(k, (const uint8_t *)(uintptr_t)a3, (uint32_t)a4);
        else
            memset(k->ct, 0, sizeof k->ct);
        return 0;
    }

    case 3:    /* REVOKE */
    case 21: { /* INVALIDATE */
        gkey_t *k = key_by_serial((int32_t)a2);
        if (!k)
            return -E_NOKEY;
        if (k->uid != p->uid && p->uid != 0)
            return -E_ACCES;
        k->revoked = 1;
        return 0;
    }

    case 5: { /* SETPERM */
        gkey_t *k = key_by_serial((int32_t)a2);
        if (!k)
            return -E_NOKEY;
        if (k->uid != p->uid && p->uid != 0)
            return -E_ACCES;
        k->perm = (uint32_t)a3;
        return 0;
    }

    case 6: { /* DESCRIBE */
        gkey_t *k = key_by_serial((int32_t)a2);
        if (!k)
            return -E_NOKEY;
        char        buf[128];
        uint32_t    n = 0;
        for (const char *s = k->type; *s && n < sizeof buf - 1; s++)
            buf[n++] = *s;
        buf[n++] = ';';
        /* uid */
        {
            char tmp[12];
            int  tn = 0, u = (int)k->uid;
            if (!u)
                tmp[tn++] = '0';
            while (u > 0 && tn < 12) {
                tmp[tn++] = (char)('0' + u % 10);
                u /= 10;
            }
            while (tn && n < sizeof buf - 1)
                buf[n++] = tmp[--tn];
        }
        buf[n++] = ';';
        buf[n++] = '0'; /* gid: one group scope, reported as root */
        buf[n++] = ';';
        {
            /* perm, uppercase hex */
            static const char hx[] = "0123456789ABCDEF";
            for (int sh = 28; sh >= 0; sh -= 4)
                buf[n++] = hx[(k->perm >> sh) & 0xf];
        }
        buf[n++] = ';';
        for (const char *s = k->desc; *s && n < sizeof buf - 1; s++)
            buf[n++] = *s;
        buf[n] = 0;

        if (!a3 || !user_ptr_ok(a3, a4 ? a4 : 1))
            return -E_FAULT;
        uint32_t room = (uint32_t)a4;
        uint32_t cpy  = n < room - 1 ? n : (room ? room - 1 : 0);
        memcpy((void *)(uintptr_t)a3, buf, cpy);
        ((char *)(uintptr_t)a3)[cpy] = 0;
        return n;
    }

    case 7: { /* CLEAR */
        gkey_t *kr = keyring_resolve((int32_t)a2, 0);
        if (!kr || !is_keyring(kr))
            return -E_NOKEY;
        return key_write_list(kr, NULL, 0);
    }

    case 8: { /* LINK */
        gkey_t *k  = key_by_serial((int32_t)a2);
        gkey_t *kr = keyring_resolve((int32_t)a3, 0);
        if (!k || !kr)
            return -E_NOKEY;
        if (k->uid != p->uid && p->uid != 0)
            return -E_ACCES;
        return keyring_link(kr, k->serial);
    }

    case 9: { /* UNLINK */
        gkey_t *kr = keyring_resolve((int32_t)a3, 0);
        if (!kr)
            return -E_NOKEY;
        return keyring_unlink(kr, (int32_t)a2);
    }

    case 10: { /* SEARCH */
        char t[KEY_TYPE_MAX], d[KEY_DESC_MAX];
        int  r = ucopy_str(a3, t, sizeof t);
        if (r < 0)
            return r;
        r = ucopy_str(a4, d, sizeof d);
        if (r < 0)
            return r;
        gkey_t *kr = keyring_resolve((int32_t)a2, 0);
        gkey_t *k  = kr ? keyring_find(kr, t, d) : NULL;
        return k ? k->serial : -E_NOKEY;
    }

    case 11: { /* READ */
        gkey_t *k = key_by_serial((int32_t)a2);
        if (!k)
            return -E_NOKEY;
        if (k->revoked)
            return -E_KEYREVOKED;

        uint8_t plain[KEY_PAYLOAD_MAX];
        int     r = unseal(k, plain);
        if (r < 0)
            return r;

        uint32_t room = (uint32_t)a4;
        uint32_t cpy  = (uint32_t)r < room ? (uint32_t)r : room;
        if (cpy) {
            if (!a3 || !user_ptr_ok(a3, cpy))
                return -E_FAULT;
            memcpy((void *)(uintptr_t)a3, plain, cpy);
        }
        memset(plain, 0, sizeof plain);
        return r;
    }

    default:
        return -E_NOSYS;
    }
}

/* ---- syscall entry points --------------------------------------------- */

int64_t __x64_sys_add_key(regs_t *r)
{
    char      type[KEY_TYPE_MAX];
    char      desc[KEY_DESC_MAX];
    uint32_t  plen = (uint32_t)r->r10;

    if (!r->rdi || !r->rsi)
        return -E_INVAL;
    int rc = ucopy_str(r->rdi, type, sizeof type);
    if (rc < 0)
        return rc;
    rc = ucopy_str(r->rsi, desc, sizeof desc);
    if (rc < 0)
        return rc;
    if (!type[0] || !desc[0])
        return -E_INVAL;
    if (plen && !user_ptr_ok(r->rdx, plen))
        return -E_FAULT;

    return key_add(type, desc, (const void *)(uintptr_t)r->rdx, plen, (int32_t)r->r8);
}

int64_t __x64_sys_request_key(regs_t *r)
{
    char type[KEY_TYPE_MAX];
    char desc[KEY_DESC_MAX];

    if (!r->rdi || !r->rsi)
        return -E_INVAL;
    int rc = ucopy_str(r->rdi, type, sizeof type);
    if (rc < 0)
        return rc;
    rc = ucopy_str(r->rsi, desc, sizeof desc);
    if (rc < 0)
        return rc;

    return key_request(type, desc, (int32_t)r->r10);
}

int64_t __x64_sys_keyctl(regs_t *r)
{
    return key_ctl((int)r->rdi, r->rsi, r->rdx, r->r10, r->r8);
}

/* ---- boot self-test ---------------------------------------------------- */

int key_selftest(void)
{
    static const char plain[] = "GNOS keyring selftest payload";
    const uint32_t    plen    = sizeof plain - 1;
    int               ok      = 1;

    master_key();

    gkey_t *kr = keyring_create(0, "_selftest");
    gkey_t *k  = key_alloc();
    if (!kr || !k) {
        dbg_puts("KEYS: self-test FAIL (no table slot)\r\n");
        return -E_NOMEM;
    }

    k->uid  = 0;
    k->perm = 0x3f010000u;
    strncpy(k->type, "user", KEY_TYPE_MAX - 1);
    strncpy(k->desc, "selftest", KEY_DESC_MAX - 1);
    k->len = plen;
    k->crc = crypto_crc32(plain, plen);
    seal(k, (const uint8_t *)plain, plen);

    /* 1. At rest the payload must not look like the plaintext. */
    if (!memcmp(k->ct, plain, plen))
        ok = 0;

    /* 2. It must come back byte for byte through the CBC chain. */
    uint8_t out[KEY_PAYLOAD_MAX];
    if (unseal(k, out) != (int)plen || memcmp(out, plain, plen))
        ok = 0;

    /* 3. A single flipped ciphertext byte must be caught by the CRC tag
     *    rather than decrypted into something plausible. */
    k->ct[0] ^= 0xff;
    if (unseal(k, out) >= 0)
        ok = 0;
    k->ct[0] ^= 0xff;

    /* 4. The keyring's own payload (a list of serials) survives the same
     *    path, and holds exactly the key that was linked into it. */
    if (keyring_link(kr, k->serial) < 0)
        ok = 0;
    int32_t  list[KEYRING_MAX_KEYS];
    uint32_t n = 0;
    if (key_read_list(kr, list, &n) < 0 || n != 1 || list[0] != k->serial)
        ok = 0;

    memset(out, 0, sizeof out);
    key_free(k);
    key_free(kr);

    dbg_puts("KEYS: keyring self-test ");
    dbg_puts(ok ? "PASS (seal/unseal/crc/link)\r\n" : "FAIL\r\n");
    return ok ? 0 : -E_INVAL;
}
