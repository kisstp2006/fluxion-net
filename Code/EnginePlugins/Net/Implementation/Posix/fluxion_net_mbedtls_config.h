/* SPDX-License-Identifier: BSD-2-Clause */
/* What Fluxion Net changes in Mbed TLS's default configuration, given to it as
 * MBEDTLS_USER_CONFIG_FILE when it is built for Linux and Android. */
#ifndef FLUXION_NET_MBEDTLS_CONFIG_H
#define FLUXION_NET_MBEDTLS_CONFIG_H

/* A client's requests run on several worker threads at once, and PSA's keys
 * (TLS 1.3's) are kept in one table for the process. */
#define MBEDTLS_THREADING_C
#define MBEDTLS_THREADING_PTHREAD

/* A client keeps no keys between runs: nothing is written to files. */
#undef MBEDTLS_PSA_CRYPTO_STORAGE_C
#undef MBEDTLS_PSA_ITS_FILE_C

#endif
