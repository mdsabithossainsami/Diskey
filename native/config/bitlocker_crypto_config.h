/* Only what BitLocker needs: AES (CBC, XTS, CCM) and SHA-256. */
#pragma once
#define MBEDTLS_HAVE_ASM
#define MBEDTLS_AES_C
#define MBEDTLS_CIPHER_MODE_CBC
#define MBEDTLS_CIPHER_MODE_XTS
#define MBEDTLS_BLOCK_CIPHER_C
#define MBEDTLS_CCM_C
#define MBEDTLS_SHA256_C
#if defined(__aarch64__)
#define MBEDTLS_AESCE_C
#define MBEDTLS_SHA256_USE_ARMV8_A_CRYPTO_IF_PRESENT
#elif defined(__x86_64__)
#define MBEDTLS_AESNI_C
#endif
