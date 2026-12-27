/* Local HTTPS. Phones only allow the share sheet and offline launch on a
 * trusted connection, so the console acts as a tiny certificate authority that
 * the user can choose to trust.
 *
 * The authority's key never leaves the console, and its certificate carries a
 * critical name constraint: it is only valid for private network addresses, so
 * even a stolen key can't be used to impersonate a website. */
#include "app.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/ecp.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/oid.h>
#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/* One served certificate. Connections hold a reference so that an address
 * change can't free it under them. */
typedef struct {
    atomic_int refs;
    mbedtls_x509_crt crt;
    mbedtls_pk_context key;
    mbedtls_ssl_config conf;
} Identity;

struct TlsConn {
    int fd;
    Identity *id;
    mbedtls_ssl_context ssl;
};

static mbedtls_pk_context ca_key;
static unsigned char ca_der[2048];
static size_t ca_len;
static char ca_name[64];
static bool ready;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static Identity *current;
static char current_ip[16];

int mbedtls_hardware_poll(void *data, unsigned char *out, size_t len, size_t *olen)
{
    (void)data;
    platform_random(out, len);
    *olen = len;
    return 0;
}

static int rng(void *ctx, unsigned char *out, size_t len)
{
    (void)ctx;
    platform_random(out, len);
    return 0;
}

static bool new_key(mbedtls_pk_context *pk)
{
    mbedtls_pk_init(pk);
    return mbedtls_pk_setup(pk, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) == 0 &&
           mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(*pk), rng, NULL) == 0;
}

static void validity(mbedtls_x509write_cert *w, int days)
{
    /* A console that has been offline may have a badly wrong clock. */
    time_t now = time(NULL);
    if (now < BUILD_TIME) now = BUILD_TIME;
    char from[16], to[16];
    struct tm tm;
    time_t a = now - 2 * 86400, b = a + (time_t)days * 86400;
    gmtime_r(&a, &tm);
    strftime(from, sizeof from, "%Y%m%d%H%M%S", &tm);
    gmtime_r(&b, &tm);
    strftime(to, sizeof to, "%Y%m%d%H%M%S", &tm);
    mbedtls_x509write_crt_set_validity(w, from, to);
}

static void serial(mbedtls_x509write_cert *w)
{
    unsigned char s[16];
    platform_random(s, sizeof s);
    s[0] = (s[0] & 0x7f) | 0x40;
    mbedtls_x509write_crt_set_serial_raw(w, s, sizeof s);
}

static bool make_ca(void)
{
    /* NameConstraints { permitted { dNSName "capture-gallery.invalid", iPAddress ... } }
     * The DNS entry matches nothing real; naming one is what rules out the rest. */
    static const unsigned char nets[][8] = {
        {10, 0, 0, 0, 255, 0, 0, 0},      {172, 16, 0, 0, 255, 240, 0, 0},
        {192, 168, 0, 0, 255, 255, 0, 0}, {169, 254, 0, 0, 255, 255, 0, 0},
        {127, 0, 0, 0, 255, 0, 0, 0},
    };
    static const char dns[] = "capture-gallery.invalid";
    unsigned char nc[128], *p = nc + 4;
    *p++ = 0x30; *p++ = 2 + sizeof dns - 1;
    *p++ = 0x82; *p++ = sizeof dns - 1;
    memcpy(p, dns, sizeof dns - 1);
    p += sizeof dns - 1;
    for (size_t i = 0; i < sizeof nets / sizeof *nets; i++) {
        *p++ = 0x30; *p++ = 10; *p++ = 0x87; *p++ = 8;
        memcpy(p, nets[i], 8);
        p += 8;
    }
    nc[0] = 0x30; nc[1] = (unsigned char)(p - nc - 2);
    nc[2] = 0xa0; nc[3] = (unsigned char)(p - nc - 4);

    unsigned char tag[2];
    platform_random(tag, 2);
    snprintf(ca_name, sizeof ca_name, "CN=" APP_NAME " %02X%02X", tag[0], tag[1]);
    if (!new_key(&ca_key)) return false;
    mbedtls_x509write_cert w;
    mbedtls_x509write_crt_init(&w);
    mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&w, &ca_key);
    mbedtls_x509write_crt_set_issuer_key(&w, &ca_key);
    validity(&w, 3650);
    serial(&w);
    int len = -1;
    if (mbedtls_x509write_crt_set_subject_name(&w, ca_name) == 0 &&
        mbedtls_x509write_crt_set_issuer_name(&w, ca_name) == 0 &&
        mbedtls_x509write_crt_set_basic_constraints(&w, 1, 0) == 0 &&
        mbedtls_x509write_crt_set_key_usage(&w, MBEDTLS_X509_KU_KEY_CERT_SIGN) == 0 &&
        mbedtls_x509write_crt_set_subject_key_identifier(&w) == 0 &&
        mbedtls_x509write_crt_set_extension(&w, MBEDTLS_OID_NAME_CONSTRAINTS,
                                            MBEDTLS_OID_SIZE(MBEDTLS_OID_NAME_CONSTRAINTS), 1, nc,
                                            (size_t)(p - nc)) == 0)
        len = mbedtls_x509write_crt_der(&w, ca_der, sizeof ca_der, rng, NULL);
    mbedtls_x509write_crt_free(&w);
    if (len <= 0) return false;
    memmove(ca_der, ca_der + sizeof ca_der - len, (size_t)len); /* written from the end */
    ca_len = (size_t)len;
    return true;
}

static bool write_private(const char *path, const void *data, size_t len)
{
    unlink(path);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return false;
    bool ok = write(fd, data, len) == (ssize_t)len;
    return close(fd) == 0 && ok;
}

/* ca.bin: the name's 64 bytes, then the certificate. ca.key: PEM. */
static bool load_ca(const char *key_path, const char *bin_path)
{
    char pem[1024] = {0};
    FILE *f = fopen(key_path, "rb");
    if (!f) return false;
    size_t n = fread(pem, 1, sizeof pem - 1, f);
    fclose(f);
    if (!(f = fopen(bin_path, "rb"))) return false;
    bool ok = fread(ca_name, 1, sizeof ca_name, f) == sizeof ca_name;
    ca_len = ok ? fread(ca_der, 1, sizeof ca_der, f) : 0;
    fclose(f);
    ca_name[sizeof ca_name - 1] = 0;
    mbedtls_pk_init(&ca_key);
    ok = ca_len > 0 && mbedtls_pk_parse_key(&ca_key, (unsigned char *)pem, n + 1, NULL, 0, rng,
                                            NULL) == 0;
    memset(pem, 0, sizeof pem);
    return ok;
}

static bool save_ca(const char *key_path, const char *bin_path)
{
    unsigned char pem[1024] = {0}, bin[sizeof ca_name + sizeof ca_der];
    if (mbedtls_pk_write_key_pem(&ca_key, pem, sizeof pem) != 0) return false;
    memcpy(bin, ca_name, sizeof ca_name);
    memcpy(bin + sizeof ca_name, ca_der, ca_len);
    bool ok = write_private(key_path, pem, strlen((char *)pem)) &&
              write_private(bin_path, bin, sizeof ca_name + ca_len);
    memset(pem, 0, sizeof pem);
    return ok;
}

static void identity_release(Identity *id)
{
    if (!id || atomic_fetch_sub(&id->refs, 1) != 1) return;
    mbedtls_ssl_config_free(&id->conf);
    mbedtls_x509_crt_free(&id->crt);
    mbedtls_pk_free(&id->key);
    free(id);
}

static Identity *make_identity(const char *ip)
{
    Identity *id = calloc(1, sizeof *id);
    if (!id) return NULL;
    id->refs = 1;
    mbedtls_x509_crt_init(&id->crt);
    mbedtls_ssl_config_init(&id->conf);
    unsigned char der[2048], ip_bin[4], loop[4] = {127, 0, 0, 1};
    int len = -1;
    inet_pton(AF_INET, ip, ip_bin);
    mbedtls_x509_san_list second = {.node = {.type = MBEDTLS_X509_SAN_IP_ADDRESS}};
    mbedtls_x509_san_list first = {.node = {.type = MBEDTLS_X509_SAN_IP_ADDRESS}, .next = &second};
    first.node.san.unstructured_name = (mbedtls_x509_buf){.p = ip_bin, .len = 4};
    second.node.san.unstructured_name = (mbedtls_x509_buf){.p = loop, .len = 4};
    mbedtls_asn1_sequence eku = {
        .buf = {MBEDTLS_ASN1_OID, MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH),
                (unsigned char *)MBEDTLS_OID_SERVER_AUTH}};

    bool key_ok = new_key(&id->key);
    mbedtls_x509write_cert w;
    mbedtls_x509write_crt_init(&w);
    mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&w, &id->key);
    mbedtls_x509write_crt_set_issuer_key(&w, &ca_key);
    validity(&w, 397);
    serial(&w);
    /* An address as the CN would be checked, and refused, as a DNS name. */
    if (key_ok && mbedtls_x509write_crt_set_subject_name(&w, "CN=" APP_NAME " server") == 0 &&
        mbedtls_x509write_crt_set_issuer_name(&w, ca_name) == 0 &&
        mbedtls_x509write_crt_set_basic_constraints(&w, 0, -1) == 0 &&
        mbedtls_x509write_crt_set_key_usage(&w, MBEDTLS_X509_KU_DIGITAL_SIGNATURE) == 0 &&
        mbedtls_x509write_crt_set_ext_key_usage(&w, &eku) == 0 &&
        mbedtls_x509write_crt_set_subject_alternative_name(&w, &first) == 0 &&
        mbedtls_x509write_crt_set_authority_key_identifier(&w) == 0)
        len = mbedtls_x509write_crt_der(&w, der, sizeof der, rng, NULL);
    mbedtls_x509write_crt_free(&w);

    if (len <= 0 || mbedtls_x509_crt_parse_der(&id->crt, der + sizeof der - len, (size_t)len) != 0 ||
        mbedtls_ssl_config_defaults(&id->conf, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0 ||
        mbedtls_ssl_conf_own_cert(&id->conf, &id->crt, &id->key) != 0) {
        identity_release(id);
        return NULL;
    }
    static const char *alpn[] = {"http/1.1", NULL};
    mbedtls_ssl_conf_alpn_protocols(&id->conf, alpn);
    mbedtls_ssl_conf_rng(&id->conf, rng, NULL);
    return id;
}

bool tls_init(void)
{
    char key_path[300], bin_path[300];
    snprintf(key_path, sizeof key_path, "%s/ca.key", g_data_root);
    snprintf(bin_path, sizeof bin_path, "%s/ca.bin", g_data_root);
    if (psa_crypto_init() != PSA_SUCCESS) return false;
    if (!load_ca(key_path, bin_path)) {
        mbedtls_pk_free(&ca_key);
        make_dirs(g_data_root);
        if (!make_ca()) return false;
        if (!save_ca(key_path, bin_path)) return false; /* a new one every boot would be useless */
    }
    ready = true;
    return true;
}

bool tls_ready(void) { return ready; }

bool tls_ca_der(const unsigned char **der, size_t *len)
{
    *der = ca_der;
    *len = ca_len;
    return ready;
}

void tls_update_ip(const char *ip)
{
    if (!ready || !strcmp(ip, current_ip)) return;
    Identity *fresh = make_identity(ip);
    if (!fresh) return;
    pthread_mutex_lock(&lock);
    Identity *old = current;
    current = fresh;
    snprintf(current_ip, sizeof current_ip, "%s", ip);
    pthread_mutex_unlock(&lock);
    identity_release(old);
}

static int io_send(void *ctx, const unsigned char *buf, size_t len)
{
    ssize_t n = send(*(int *)ctx, buf, len, 0);
    return n < 0 ? MBEDTLS_ERR_NET_SEND_FAILED : (int)n;
}

static int io_recv(void *ctx, unsigned char *buf, size_t len)
{
    ssize_t n = recv(*(int *)ctx, buf, len, 0);
    return n < 0 ? MBEDTLS_ERR_NET_RECV_FAILED : (int)n;
}

TlsConn *tls_accept(int fd)
{
    TlsConn *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    pthread_mutex_lock(&lock);
    c->id = current;
    if (c->id) c->id->refs++;
    pthread_mutex_unlock(&lock);
    c->fd = fd;
    mbedtls_ssl_init(&c->ssl);
    if (c->id && mbedtls_ssl_setup(&c->ssl, &c->id->conf) == 0) {
        mbedtls_ssl_set_bio(&c->ssl, &c->fd, io_send, io_recv, NULL);
        if (mbedtls_ssl_handshake(&c->ssl) == 0) return c;
    }
    mbedtls_ssl_free(&c->ssl);
    identity_release(c->id);
    free(c);
    return NULL;
}

long tls_read(TlsConn *c, void *buf, size_t len)
{
    int n = mbedtls_ssl_read(&c->ssl, buf, len);
    return n > 0 ? n : -1;
}

bool tls_write(TlsConn *c, const void *buf, size_t len)
{
    for (const unsigned char *p = buf; len;) {
        int n = mbedtls_ssl_write(&c->ssl, p, len);
        if (n <= 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

void tls_close(TlsConn *c)
{
    mbedtls_ssl_close_notify(&c->ssl);
    mbedtls_ssl_free(&c->ssl);
    identity_release(c->id);
    free(c);
}
