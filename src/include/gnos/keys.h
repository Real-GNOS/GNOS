/* SPDX-License-Identifier: GPL-2.0 */
/*
 * keys.h — key retention: add_key(2), request_key(2), keyctl(2). (GPLv2)
 *
 * The point of this subsystem, beyond the ABI, is that it is the first real
 * consumer of src/crypto: every key payload is stored AES-128-CBC encrypted
 * under a per-boot master key derived with SHA-256, and tagged with CRC-32
 * so a corrupted record is detected instead of decrypted into garbage.
 * Before this file, crypto_selftest() was the only caller of the crypto
 * primitives in the whole tree.
 *
 * Scope is honest: in-memory keys, one process-scoped keyring, no upcall to
 * request-key(8), no big_key/trusted/encrypted key types backed by TPM.
 */
#ifndef GNUCOS_KEYS_H
#define GNUCOS_KEYS_H

#include <stdint.h>

/* Linux KEY_SPEC_* pseudo keyring ids. */
#define KEY_SPEC_THREAD_KEYRING    (-1)
#define KEY_SPEC_PROCESS_KEYRING   (-2)
#define KEY_SPEC_SESSION_KEYRING   (-3)
#define KEY_SPEC_USER_KEYRING      (-4)
#define KEY_SPEC_USER_SESSION_KEYRING (-5)
#define KEY_SPEC_GROUP_KEYRING     (-6)

int keyring_init(void);

/* Core operations; the syscall entry points below are thin wrappers that
 * copy arguments in from user space. */
int32_t key_add(const char *type, const char *desc, const void *payload, uint32_t plen,
                int32_t keyring);
int32_t key_request(const char *type, const char *desc, int32_t dest);
int64_t key_ctl(int cmd, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);

/* Boot-time proof that a payload really is sealed at rest: creates a key,
 * checks the stored bytes are not the plaintext, unseals it back, flips one
 * ciphertext byte and requires the CRC tag to catch it. */
int key_selftest(void);

#endif /* GNUCOS_KEYS_H */
