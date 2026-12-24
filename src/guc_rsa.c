// The check of a signature, as the boot ROM does it for GuC when HuC is to be
// authenticated: RSA with 3072 bits, and PSS with SHA-384 and a salt of 48
// bytes (RFC 8017). Which of all there is it is was found by trying: opened
// with the key GuC gives the boot ROM, HuC 8.2.10's signature is that, of the
// CSS header and the code as they're moved. It needs nothing secret: a key to
// check with is public, and GuC's firmware brings it.
//
// The numbers are little-endian, in the key as in the signature.
#include "guc.h"
#include <string.h>

enum { LIMBS = KEY_BYTES / 8, HASH_BYTES = 48 };
typedef unsigned __int128 u128;

/** Whether a isn't below n. */
static bool reaches(const u64 a[LIMBS], const u64 n[LIMBS]) {
  for (int i = LIMBS - 1; i >= 0; i--)
    if (a[i] != n[i]) return a[i] > n[i];
  return true;
}
static void less(u64 a[LIMBS], const u64 n[LIMBS]) {
  u64 borrow = 0;
  for (int i = 0; i < LIMBS; i++) {
    const u128 v = (u128)a[i] - n[i] - borrow;
    a[i] = (u64)v;
    borrow = (u64)(v >> 64) & 1;
  }
}
/** a * 2, mod n, of one below n. */
static void twice(u64 a[LIMBS], const u64 n[LIMBS]) {
  const bool over = a[LIMBS - 1] >> 63;
  for (int i = LIMBS - 1; i > 0; i--) a[i] = a[i] << 1 | a[i - 1] >> 63;
  a[0] <<= 1;
  if (over || reaches(a, n)) less(a, n);
}
/** Montgomery's product: to = a * b / 2^3072, mod n; inverse is -1/n mod 2^64. */
static void product(u64 to[LIMBS], const u64 a[LIMBS], const u64 b[LIMBS], const u64 n[LIMBS], u64 inverse) {
  u64 t[LIMBS + 2] = {0};
  for (int i = 0; i < LIMBS; i++) {
    u128 v = 0;
    for (int j = 0; j < LIMBS; j++) {
      v += (u128)a[i] * b[j] + t[j];
      t[j] = (u64)v;
      v >>= 64;
    }
    v += t[LIMBS];
    t[LIMBS] = (u64)v;
    t[LIMBS + 1] = (u64)(v >> 64);
    const u64 m = t[0] * inverse;
    v = ((u128)m * n[0] + t[0]) >> 64;
    for (int j = 1; j < LIMBS; j++) {
      v += (u128)m * n[j] + t[j];
      t[j - 1] = (u64)v;
      v >>= 64;
    }
    v += t[LIMBS];
    t[LIMBS - 1] = (u64)v;
    t[LIMBS] = t[LIMBS + 1] + (u64)(v >> 64);
  }
  if (t[LIMBS] != 0 || reaches(t, n)) less(t, n);
  memcpy(to, t, LIMBS * sizeof *to);
}

bool rsa_open(const u8 modulus[KEY_BYTES], u32 exponent, const u8 signature[KEY_BYTES], u8 opened[KEY_BYTES]) {
  u64 n[LIMBS], s[LIMBS], one[LIMBS] = {1}, r[LIMBS];
  memcpy(n, modulus, sizeof n);
  memcpy(s, signature, sizeof s);
  memset(opened, 0, KEY_BYTES);
  // (An even number has no inverse, and one that's shorter is no key of this kind.)
  if (!(n[0] & 1) || !(n[LIMBS - 1] >> 63) || exponent == 0 || reaches(s, n)) return false;
  u64 inverse = 1;
  for (int i = 0; i < 6; i++) inverse *= 2 - n[0] * inverse;
  inverse = -inverse;
  // Times 2^3072, as the products take them.
  memcpy(r, one, sizeof r);
  for (int i = 0; i < KEY_BYTES * 8; i++) twice(s, n), twice(r, n);
  for (int i = 31; i >= 0; i--) {
    product(r, r, r, n, inverse);
    if (exponent >> i & 1) product(r, r, s, n, inverse);
  }
  product(r, r, one, n, inverse);
  memcpy(opened, r, sizeof r);
  return true;
}

bool pss_right(const u8 opened[KEY_BYTES], const u8 hash[HASH_BYTES]) {
  enum { MASKED = KEY_BYTES - HASH_BYTES - 1, ZEROES = MASKED - HASH_BYTES - 1 };
  u8 m[KEY_BYTES], seed[HASH_BYTES + 4], d[HASH_BYTES], whole[8 + 2 * HASH_BYTES] = {0};
  for (int i = 0; i < KEY_BYTES; i++) m[i] = opened[KEY_BYTES - 1 - i];
  // {masked: zeroes, 1, the salt; the hash of eight zeroes, the message's hash and the salt; bc}, a bit less than the key.
  if (m[KEY_BYTES - 1] != 0xbc || m[0] >> 7) return false;
  memcpy(seed, m + MASKED, HASH_BYTES);
  for (int i = 0; i < MASKED; i++) {
    if (i % HASH_BYTES == 0) {
      const u8 count[4] = {0, 0, 0, (u8)(i / HASH_BYTES)};
      memcpy(seed + HASH_BYTES, count, 4);
      sha384(seed, sizeof seed, d);
    }
    m[i] ^= d[i % HASH_BYTES];
  }
  m[0] &= 0x7f;
  for (int i = 0; i < ZEROES; i++)
    if (m[i] != 0) return false;
  if (m[ZEROES] != 1) return false;
  memcpy(whole + 8, hash, HASH_BYTES);
  memcpy(whole + 8 + HASH_BYTES, m + ZEROES + 1, HASH_BYTES);
  sha384(whole, sizeof whole, d);
  return memcmp(d, m + MASKED, HASH_BYTES) == 0;
}
