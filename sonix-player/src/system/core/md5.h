#ifndef MD5_H
#define MD5_H

#include <stddef.h>

// MD5 for compatibility with the Qobuz request and Subsonic token protocols.
// It does not provide transport security or safe password storage.

#define MD5_DIGEST_LEN 16
#define MD5_HEX_LEN 33 // 32 characters plus the terminator

void md5(const void *data, size_t len, unsigned char out[MD5_DIGEST_LEN]);

// The same, written as lower-case hex: the form the signature takes in the URL.
void md5_hex(const void *data, size_t len, char out[MD5_HEX_LEN]);

#endif /* MD5_H */
