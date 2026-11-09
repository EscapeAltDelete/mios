#pragma once
#include <openssl/ssl.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/err.h>
#include <stdint.h>

#define MIOS_SERVICE_PORT 49177
#define MIOS_SERVICE_MAGIC 0x344f494du
enum { MIOS_VIDEO = 1, MIOS_AUDIO = 2, MIOS_INPUT = 3, MIOS_PAIR = 4, MIOS_REVOKE = 5 };
enum { MIOS_DATA = 1, MIOS_STATUS = 2, MIOS_EXIT = 3 };
typedef struct { uint32_t type, size; } MIOSRecord;

/* Certificate chains are deliberately replaced by explicit peer pins after the
   handshake. Unknown peers may only enter the mutually approved pairing flow. */
static inline int miosVerify(int ok, X509_STORE_CTX *context) { (void)ok; (void)context; return 1; }

static inline SSL_CTX *miosContext(int server) {
    SSL_CTX *context = SSL_CTX_new(server ? TLS_server_method() : TLS_client_method());
    if (!context) return NULL;
    if (!SSL_CTX_set_min_proto_version(context, TLS1_3_VERSION) ||
        !SSL_CTX_set_max_proto_version(context, TLS1_3_VERSION)) { SSL_CTX_free(context); return NULL; }
    SSL_CTX_set_options(context, SSL_OP_NO_TICKET | SSL_OP_NO_RENEGOTIATION);
    SSL_CTX_set_session_cache_mode(context, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_num_tickets(context, 0);
    SSL_CTX_set_verify(context, SSL_VERIFY_PEER | (server ? SSL_VERIFY_FAIL_IF_NO_PEER_CERT : 0), miosVerify);
    SSL_CTX_set_verify_depth(context, 1);
    SSL_CTX_set_max_cert_list(context, 16384);
    return context;
}

static inline SSL_CTX *miosDatagramContext(int server) {
    SSL_CTX *context = SSL_CTX_new(server ? DTLS_server_method() : DTLS_client_method());
    if (!context) return NULL;
    if (!SSL_CTX_set_min_proto_version(context, DTLS1_2_VERSION) || !SSL_CTX_set_max_proto_version(context, DTLS1_2_VERSION) ||
        SSL_CTX_set_tlsext_use_srtp(context, "SRTP_AES128_CM_SHA1_80")) { SSL_CTX_free(context); return NULL; }
    SSL_CTX_set_options(context, SSL_OP_NO_TICKET | SSL_OP_NO_RENEGOTIATION);
    SSL_CTX_set_verify(context, SSL_VERIFY_PEER | (server ? SSL_VERIFY_FAIL_IF_NO_PEER_CERT : 0), miosVerify);
    SSL_CTX_set_verify_depth(context, 1);
    SSL_CTX_set_max_cert_list(context, 16384);
    return context;
}

static inline BIO *miosNewIdentity(void) {
    EVP_PKEY *key = EVP_PKEY_Q_keygen(NULL, NULL, "EC", "prime256v1");
    X509 *certificate = X509_new(); BIO *pem = BIO_new(BIO_s_mem());
    unsigned char random[16];
    int valid = key && certificate && pem && RAND_bytes(random, sizeof random) == 1;
    if (valid) {
        random[0] &= 0x7f;
        BIGNUM *serial = BN_bin2bn(random, sizeof random, NULL);
        valid = serial && BN_to_ASN1_INTEGER(serial, X509_get_serialNumber(certificate)) &&
            X509_set_version(certificate, 2) && X509_gmtime_adj(X509_getm_notBefore(certificate), -300) &&
            X509_gmtime_adj(X509_getm_notAfter(certificate), 315360000L) && X509_set_pubkey(certificate, key);
        BN_free(serial);
        X509_NAME *name = X509_get_subject_name(certificate);
        valid = valid && X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char *)"mios", -1, -1, 0) &&
            X509_set_issuer_name(certificate, name) && X509_sign(certificate, key, EVP_sha256()) > 0 &&
            PEM_write_bio_PrivateKey(pem, key, NULL, NULL, 0, NULL, NULL) && PEM_write_bio_X509(pem, certificate);
    }
    EVP_PKEY_free(key); X509_free(certificate);
    if (!valid) { BIO_free(pem); return NULL; }
    return pem;
}

static inline int miosIdentity(SSL_CTX *context, const void *bytes, int length) {
    BIO *pem = BIO_new_mem_buf(bytes, length);
    if (!pem) return 0;
    EVP_PKEY *key = PEM_read_bio_PrivateKey(pem, NULL, NULL, NULL);
    X509 *certificate = PEM_read_bio_X509(pem, NULL, NULL, NULL);
    int valid = key && certificate && SSL_CTX_use_PrivateKey(context, key) && SSL_CTX_use_certificate(context, certificate) &&
        SSL_CTX_check_private_key(context);
    EVP_PKEY_free(key); X509_free(certificate); BIO_free(pem);
    return valid;
}

static inline int miosFingerprint(X509 *certificate, unsigned char output[32]) {
    unsigned length = 0;
    return certificate && X509_digest(certificate, EVP_sha256(), output, &length) && length == 32;
}

static inline int miosPairCode(SSL *connection, char text[40]) {
    unsigned char code[16];
    if (!SSL_export_keying_material(connection, code, sizeof code, "mios 0.4 pairing", 16, NULL, 0, 0)) return 0;
    static const char hex[] = "0123456789ABCDEF";
    unsigned n = 0;
    for (unsigned i = 0; i < sizeof code; ++i) {
        if (i && i % 4 == 0) text[n++] = '-';
        text[n++] = hex[code[i] >> 4]; text[n++] = hex[code[i] & 15];
    }
    text[n] = 0;
    return 1;
}
