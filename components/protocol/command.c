// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "command.h"

#include <string.h>
#include <strings.h>

typedef enum status {
    ST_OK,
    ST_CLOSE,
    ST_RANGE,
    // Airfrog failed, for example to save a setting.
    ST_INTERNAL,
    ST_UPDATE_IN_PROGRESS,
    ST_IMAGE_INVALID,
    ST_RESTARTING,
    ST_EXISTS,
    ST_NO_ENTRY,
    ST_NO_SPACE,
    ST_NOT_PERMITTED,
    ST_SIGNATURE_INVALID,
} status_t;

static bool all_zero(const uint8_t *p, size_t len) {
    uint8_t any = 0;
    for (size_t i = 0; i < len; i++) {
        any |= p[i];
    }
    return any == 0;
}

// Writes the first max bytes of s at most.
static size_t put_text_max(uint8_t *p, const char *s, size_t max) {
    const char *end = memchr(s, '\0', max);
    size_t n = end ? (size_t)(end - s) : max;
    af_put16(p, (uint16_t)n);
    memcpy(p + 2, s, n);
    return 2 + n;
}

// Reads a text field at *pos into out, which holds max bytes and a
// terminator. A field that runs past the end is ST_CLOSE, and one longer than
// max or containing a zero byte is ST_RANGE.
static status_t get_text(const uint8_t *p, size_t len, size_t *pos,
                         char *out, size_t max) {
    if (len - *pos < 2) {
        return ST_CLOSE;
    }
    size_t n = af_get16(p + *pos);
    *pos += 2;
    if (len - *pos < n) {
        return ST_CLOSE;
    }
    const uint8_t *s = p + *pos;
    *pos += n;
    if (n > max || memchr(s, 0, n) != NULL) {
        return ST_RANGE;
    }
    memcpy(out, s, n);
    out[n] = '\0';
    return ST_OK;
}

static bool ldh(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '-';
}

// Whether s[0..n) is 1 to AF_LABEL_MAX letters, digits and hyphens.
static bool label_valid(const char *s, size_t n) {
    if (n == 0 || n > AF_LABEL_MAX) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (!ldh(s[i])) {
            return false;
        }
    }
    return true;
}

bool af_hostname_valid(const char *s) {
    size_t n = strlen(s);
    return label_valid(s, n) && s[0] != '-' && s[n - 1] != '-';
}

bool af_boot_window_valid(uint16_t ms) {
    return ms <= AF_BOOT_WINDOW_MAX_MS || ms == AF_BOOT_WINDOW_AUTO;
}

bool af_rescan_valid(uint32_t s) {
    return s == 0 || s >= AF_RESCAN_MIN_S;
}

bool af_rescan_db_valid(uint16_t db) {
    return db >= 1 && db <= AF_RESCAN_DB_MAX;
}

bool af_host_alias_valid(const char *s) {
    size_t n = strlen(s);
    if (n == 0 || n > AF_HOST_ALIAS_MAX) {
        return false;
    }
    for (const char *start = s;;) {
        const char *dot = strchr(start, '.');
        size_t len = dot ? (size_t)(dot - start) : strlen(start);
        if (!label_valid(start, len)) {
            return false;
        }
        if (!dot) {
            return true;
        }
        start = dot + 1;
    }
}

// Whether s[0..n) is a decimal number up to max without leading zeros.
static bool decimal(const char *s, size_t n, unsigned max) {
    if (n == 0 || n > 5 || (n > 1 && s[0] == '0')) {
        return false;
    }
    unsigned v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
        v = v * 10 + (unsigned)(s[i] - '0');
    }
    return v <= max;
}

static bool ipv4_valid(const char *s, size_t n) {
    unsigned parts = 0;
    for (size_t start = 0;;) {
        const char *dot = memchr(s + start, '.', n - start);
        size_t len = dot ? (size_t)(dot - (s + start)) : n - start;
        if (!decimal(s + start, len, 255)) {
            return false;
        }
        parts++;
        if (!dot) {
            return parts == 4;
        }
        start += len + 1;
    }
}

static bool hex_digit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

// Whether s[0..n) is an IPv6 address as a browser writes it (WHATWG URL,
// "IPv6 serializer"): lower-case hex groups without leading zeros, and the
// first longest run of two or more zero groups as ::.
static bool ipv6_valid(const char *s, size_t n) {
    uint16_t groups[8];
    unsigned count = 0;
    int gap = -1;
    size_t i = 0;
    if (n >= 2 && s[0] == ':' && s[1] == ':') {
        gap = 0;
        i = 2;
    }
    while (i < n) {
        size_t len = 0;
        unsigned v = 0;
        while (i + len < n && hex_digit(s[i + len]) && len < 5) {
            char c = s[i + len];
            v = v * 16 + (unsigned)(c <= '9' ? c - '0' : c - 'a' + 10);
            len++;
        }
        if (len == 0 || len > 4 || count == 8) {
            return false;
        }
        groups[count++] = (uint16_t)v;
        i += len;
        if (i == n) {
            break;
        }
        if (s[i] != ':' || i + 1 == n) {
            return false;
        }
        i++;
        if (s[i] == ':') {
            if (gap >= 0) {
                return false;
            }
            gap = (int)count;
            i++;
        }
    }
    if (gap < 0 ? count != 8 : count > 7) {
        return false;
    }
    uint16_t full[8] = {0};
    unsigned head = gap < 0 ? count : (unsigned)gap;
    memcpy(full, groups, head * sizeof(full[0]));
    memcpy(full + 8 - (count - head), groups + head,
           (count - head) * sizeof(full[0]));
    // The address as the serializer writes it.
    unsigned best = 0, best_len = 0;
    for (unsigned k = 0; k < 8;) {
        unsigned run = 0;
        while (k + run < 8 && full[k + run] == 0) {
            run++;
        }
        if (run > best_len) {
            best = k;
            best_len = run;
        }
        k += run ? run : 1;
    }
    char out[40];
    size_t o = 0;
    for (unsigned k = 0; k < 8; k++) {
        if (best_len >= 2 && k == best) {
            out[o++] = ':';
            if (k == 0) {
                out[o++] = ':';
            }
            k += best_len - 1;
            continue;
        }
        bool lead = true;
        for (int shift = 12; shift >= 0; shift -= 4) {
            unsigned d = (full[k] >> shift) & 0xF;
            if (d || !lead || shift == 0) {
                out[o++] = "0123456789abcdef"[d];
                lead = false;
            }
        }
        if (k < 7) {
            out[o++] = ':';
        }
    }
    out[o] = '\0';
    return o == n && memcmp(out, s, n) == 0;
}

bool af_authorised_website_valid(const char *s) {
    size_t n = strlen(s);
    if (n > AF_AUTHORISED_WEBSITE_MAX) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (s[i] >= 'A' && s[i] <= 'Z') {
            return false;
        }
    }
    const char *host;
    // The scheme's default port, which a browser leaves out.
    const char *default_port;
    if (strncmp(s, "https://", 8) == 0) {
        host = s + 8;
        default_port = ":443";
    } else if (strncmp(s, "http://", 7) == 0) {
        host = s + 7;
        default_port = ":80";
    } else {
        return false;
    }
    const char *port;
    if (host[0] == '[') {
        port = strchr(host, ']');
        if (!port || !ipv6_valid(host + 1, (size_t)(port - host - 1))) {
            return false;
        }
        port++;
    } else {
        port = strchr(host, ':');
        if (!port) {
            port = s + n;
        }
        size_t len = (size_t)(port - host);
        char name[AF_HOST_ALIAS_MAX + 1];
        if (len == 0 || len > AF_HOST_ALIAS_MAX) {
            return false;
        }
        memcpy(name, host, len);
        name[len] = '\0';
        if (!af_host_alias_valid(name)) {
            return false;
        }
        // A host whose last label is a number is an IPv4 address.
        const char *last = strrchr(name, '.');
        last = last ? last + 1 : name;
        if (strspn(last, "0123456789") == strlen(last) &&
            !ipv4_valid(name, len)) {
            return false;
        }
    }
    return *port == '\0' ||
           (*port == ':' && strcmp(port, default_port) != 0 &&
            decimal(port + 1, strlen(port + 1), 65535));
}

bool af_interface_ap(af_interface_t interface) {
    return interface == AF_INTERFACE_AP ||
           interface == AF_INTERFACE_AP_FIRST_SETUP ||
           interface == AF_INTERFACE_AP_BUTTON;
}

bool af_version_parse(const char *s, size_t max, uint32_t version[3]) {
    size_t n = strnlen(s, max);
    unsigned part = 0;
    size_t digits = 0;
    version[0] = version[1] = version[2] = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] >= '0' && s[i] <= '9' && digits < 9) {
            version[part] = version[part] * 10 + (uint32_t)(s[i] - '0');
            digits++;
        } else if (s[i] == '.' && digits > 0 && part < 2) {
            part++;
            digits = 0;
        } else {
            return false;
        }
    }
    return part == 2 && digits > 0;
}

void af_image_commit_parse(const uint8_t *image_commit,
                           char commit[AF_COMMIT_MAX + 1]) {
    commit[0] = '\0';
    size_t n = 0;
    while (n < AF_IMAGE_COMMIT_LEN &&
           ((image_commit[n] >= '0' && image_commit[n] <= '9') ||
            (image_commit[n] >= 'a' && image_commit[n] <= 'f'))) {
        n++;
    }
    if (n < 4) {
        return;
    }
    for (size_t i = n; i < AF_IMAGE_COMMIT_LEN; i++) {
        if (image_commit[i] != 0) {
            return;
        }
    }
    memcpy(commit, image_commit, n);
    commit[n] = '\0';
}

void af_factory_info(const char *project, const char *version_text,
                     const uint8_t *image_commit, uint8_t version[3],
                     char commit[AF_COMMIT_MAX + 1]) {
    memset(version, 0, 3);
    commit[0] = '\0';
    if (strncmp(project, AF_FACTORY_PROJECT, AF_IMAGE_VERSION_LEN) != 0) {
        return;
    }
    uint32_t v[3];
    if (af_version_parse(version_text, AF_IMAGE_VERSION_LEN, v)) {
        for (int i = 0; i < 3; i++) {
            version[i] = (uint8_t)v[i];
        }
    }
    af_image_commit_parse(image_commit, commit);
}

static size_t hw_info(const af_platform_t *pf, uint8_t *r) {
    af_hw_info_t info = {0};
    pf->get_hw_info(pf->ctx, &info);
    memset(r, 0, AF_HW_INFO_LEN);
    af_put16(r + AF_HW_INFO_CHIP_OFFSET, info.chip);
    memcpy(r + AF_HW_INFO_CHIP_REV_OFFSET, info.chip_rev, 2);
    af_put32(r + AF_HW_INFO_FLASH_OFFSET, info.flash);
    af_put32(r + AF_HW_INFO_PSRAM_OFFSET, info.psram);
    memcpy(r + AF_HW_INFO_MAC_OFFSET, info.mac, 6);
    af_put16(r + AF_HW_INFO_MODEL_OFFSET, info.model);
    // "AF" in hex, then the factory MAC address.
    static const char digits[] = "0123456789ABCDEF";
    uint8_t *serial = r + AF_HW_INFO_SERIAL_OFFSET;
    memcpy(serial, "4146", 4);
    for (int i = 0; i < 6; i++) {
        serial[4 + 2 * i] = (uint8_t)digits[info.factory_mac[i] >> 4];
        serial[5 + 2 * i] = (uint8_t)digits[info.factory_mac[i] & 0xF];
    }
    return AF_HW_INFO_LEN;
}

static size_t fw_info(const af_platform_t *pf, uint8_t *r) {
    af_fw_info_t info = {0};
    pf->get_fw_info(pf->ctx, &info);
    memset(r, 0, AF_FW_INFO_HEAD);
    memcpy(r + AF_FW_INFO_VERSION_OFFSET, info.version, 3);
    af_put16(r + AF_FW_INFO_BOOTLOADER_OFFSET, info.bootloader);
    memcpy(r + AF_FW_INFO_WAMR_OFFSET, info.wamr, 3);
    memcpy(r + AF_FW_INFO_SHA256_OFFSET, info.sha256, AF_SHA256_LEN);
    size_t n = AF_FW_INFO_HEAD +
               put_text_max(r + AF_FW_INFO_HEAD, info.commit, AF_COMMIT_MAX);
    memcpy(r + n, info.factory_version, 3);
    n += 3;
    n += put_text_max(r + n, info.factory_commit, AF_COMMIT_MAX);
    return n + put_text_max(r + n, info.bootloader_commit, AF_COMMIT_MAX);
}

static size_t wifi_sta(const af_platform_t *pf, uint8_t *r) {
    af_wifi_sta_t sta = {0};
    pf->get_wifi_sta(pf->ctx, &sta);
    memset(r, 0, AF_WIFI_STA_HEAD);
    af_put16(r + AF_WIFI_STA_STATE_OFFSET, sta.state);
    r[AF_WIFI_STA_RSSI_OFFSET] = (uint8_t)sta.rssi;
    memcpy(r + AF_WIFI_STA_IPV4_OFFSET, sta.ipv4.addr, 4);
    memcpy(r + AF_WIFI_STA_IPV6_OFFSET, sta.ipv6, 16);
    af_put16(r + AF_WIFI_STA_IPV4_MODE_OFFSET, sta.ipv4.mode);
    af_put16(r + AF_WIFI_STA_FLAGS_OFFSET,
             sta.password ? AF_STA_FLAG_PASSWORD : 0);
    memcpy(r + AF_WIFI_STA_IPV4_NETMASK_OFFSET, sta.ipv4.netmask, 4);
    memcpy(r + AF_WIFI_STA_IPV4_GATEWAY_OFFSET, sta.ipv4.gateway, 4);
    memcpy(r + AF_WIFI_STA_IPV4_DNS_OFFSET, sta.ipv4.dns, 4);
    af_put16(r + AF_WIFI_STA_REASON_OFFSET, sta.reason);
    return AF_WIFI_STA_HEAD + af_put_text(r + AF_WIFI_STA_HEAD, sta.ssid);
}

static size_t wifi_ap(const af_platform_t *pf, uint8_t *r) {
    af_wifi_ap_t ap = {0};
    pf->get_wifi_ap(pf->ctx, &ap);
    memset(r, 0, AF_WIFI_AP_HEAD);
    af_put16(r + AF_WIFI_AP_STATE_OFFSET, ap.state);
    af_put16(r + AF_WIFI_AP_STATIONS_OFFSET, ap.stations);
    memcpy(r + AF_WIFI_AP_IPV4_OFFSET, ap.ipv4, 4);
    memcpy(r + AF_WIFI_AP_IPV6_OFFSET, ap.ipv6, 16);
    return AF_WIFI_AP_HEAD + af_put_text(r + AF_WIFI_AP_HEAD, ap.ssid);
}

// Whether a netmask's 1 bits are contiguous from the top.
static bool netmask_valid(const uint8_t *m) {
    uint32_t v = (uint32_t)m[0] << 24 | (uint32_t)m[1] << 16 |
                 (uint32_t)m[2] << 8 | m[3];
    return (~v & (~v + 1u)) == 0;
}

static status_t set_wifi(const af_core_t *core, const af_caller_t *caller,
                         const af_platform_t *pf, const uint8_t *p,
                         size_t len) {
    if (len < AF_SET_WIFI_STA_HEAD) {
        return ST_CLOSE;
    }
    af_wifi_config_t cfg = {0};
    cfg.ipv4.mode = af_get16(p + AF_SET_WIFI_STA_IPV4_MODE_OFFSET);
    uint16_t flags = af_get16(p + AF_SET_WIFI_STA_FLAGS_OFFSET);
    cfg.keep_password = (flags & AF_SET_STA_FLAG_KEEP_PASSWORD) != 0;
    size_t pos = AF_SET_WIFI_STA_HEAD;
    status_t st = get_text(p, len, &pos, cfg.ssid, AF_SSID_MAX);
    status_t st2 = st == ST_CLOSE
                       ? ST_CLOSE
                       : get_text(p, len, &pos, cfg.password,
                                  AF_WIFI_PASSWORD_MAX);
    if (st == ST_CLOSE || st2 == ST_CLOSE || pos != len) {
        return ST_CLOSE;
    }
    if (!core->password.set && af_interface_ap(caller->interface)) {
        return ST_NOT_PERMITTED;
    }
    if (st != ST_OK || st2 != ST_OK) {
        return ST_RANGE;
    }
    size_t pass_len = strlen(cfg.password);
    if (cfg.ssid[0] == '\0' ||
        (pass_len > 0 && pass_len < AF_WIFI_PASSWORD_MIN) ||
        (flags & ~AF_SET_STA_FLAG_KEEP_PASSWORD) != 0 ||
        (cfg.keep_password && pass_len > 0)) {
        return ST_RANGE;
    }
    if (cfg.ipv4.mode == AF_IPV4_MODE_STATIC) {
        memcpy(cfg.ipv4.addr, p + AF_SET_WIFI_STA_IPV4_OFFSET, 4);
        memcpy(cfg.ipv4.netmask, p + AF_SET_WIFI_STA_IPV4_NETMASK_OFFSET, 4);
        memcpy(cfg.ipv4.gateway, p + AF_SET_WIFI_STA_IPV4_GATEWAY_OFFSET, 4);
        memcpy(cfg.ipv4.dns, p + AF_SET_WIFI_STA_IPV4_DNS_OFFSET, 4);
        if (all_zero(cfg.ipv4.addr, 4) || all_zero(cfg.ipv4.netmask, 4) ||
            !netmask_valid(cfg.ipv4.netmask)) {
            return ST_RANGE;
        }
    } else if (cfg.ipv4.mode != AF_IPV4_MODE_DHCP) {
        return ST_RANGE;
    }
    return pf->set_wifi_sta(pf->ctx, &cfg) ? ST_OK : ST_INTERNAL;
}

static status_t set_password(af_core_t *core, const af_caller_t *caller,
                             const af_platform_t *pf, const uint8_t *p,
                             size_t len) {
    if (len != AF_SET_PASSWORD_LEN) {
        return ST_CLOSE;
    }
    const uint8_t *salt = p + AF_SET_PASSWORD_SALT_OFFSET;
    uint8_t key[AF_KEY_LEN];
    memcpy(key, p + AF_SET_PASSWORD_KEY_OFFSET, AF_KEY_LEN);
    // A logged-in client sends K XOR HMAC-SHA256(S, "password" ‖ salt).
    if (caller->session_key) {
        uint8_t pad[AF_SHA256_LEN];
        af_hmac_t h;
        af_hmac_init(&h, caller->session_key, AF_KEY_LEN);
        af_hmac_update(&h, AF_PASSWORD_LABEL, strlen(AF_PASSWORD_LABEL));
        af_hmac_update(&h, salt, AF_SALT_LEN);
        af_hmac_final(&h, pad);
        for (size_t i = 0; i < AF_KEY_LEN; i++) {
            key[i] ^= pad[i];
        }
    }
    af_password_t pw = {.set = !all_zero(key, AF_KEY_LEN)};
    if (!pw.set && !all_zero(salt, AF_SALT_LEN)) {
        return ST_RANGE;
    }
    if (pw.set) {
        memcpy(pw.key, key, AF_KEY_LEN);
        memcpy(pw.salt, salt, AF_SALT_LEN);
    }
    if (!pf->save_password(pf->ctx, &pw)) {
        return ST_INTERNAL;
    }
    core->password = pw;
    return ST_OK;
}

// SET_HOSTNAME's and LOOKUP_HOSTNAME's request.
static status_t get_hostname_field(const uint8_t *p, size_t len, char *name) {
    size_t pos = 0;
    status_t st = get_text(p, len, &pos, name, AF_HOSTNAME_MAX);
    if (st == ST_CLOSE || pos != len) {
        return ST_CLOSE;
    }
    if (st != ST_OK || !af_hostname_valid(name)) {
        return ST_RANGE;
    }
    return ST_OK;
}

static status_t set_hostname(const af_platform_t *pf, const uint8_t *p,
                             size_t len) {
    char name[AF_HOSTNAME_MAX + 1];
    status_t st = get_hostname_field(p, len, name);
    if (st != ST_OK) {
        return st;
    }
    return pf->set_hostname(pf->ctx, name) ? ST_OK : ST_INTERNAL;
}

static status_t lookup_hostname(const af_platform_t *pf, const uint8_t *p,
                                size_t len, uint8_t *reply, size_t *out) {
    char name[AF_HOSTNAME_MAX + 1];
    status_t st = get_hostname_field(p, len, name);
    if (st != ST_OK) {
        return st;
    }
    uint32_t ipv4 = pf->lookup_hostname(pf->ctx, name);
    memcpy(reply + AF_LOOKUP_HOSTNAME_IPV4_OFFSET, &ipv4, sizeof(ipv4));
    *out = AF_LOOKUP_HOSTNAME_LEN;
    return ST_OK;
}

// The host aliases and the authorised websites have the same layout.
_Static_assert(AF_HOST_ALIASES_COUNT_OFFSET ==
                       AF_AUTHORISED_WEBSITES_COUNT_OFFSET &&
                   AF_HOST_ALIASES_HEAD == AF_AUTHORISED_WEBSITES_HEAD,
               "list layouts match");

// A list of texts in a setting: the host aliases or the authorised websites.
typedef struct list {
    uint8_t *count;
    // The first entry. Each is size bytes with its terminator.
    char *entry;
    size_t size;
    unsigned max;
    bool (*valid)(const char *s);
    // Entries are saved in lower case.
    bool lower;
} list_t;

static char *list_entry(const list_t *l, unsigned i) {
    return l->entry + i * l->size;
}

// Reads an entry's text field at *pos into out, which holds l->size bytes.
static status_t get_entry(const list_t *l, const uint8_t *p, size_t len,
                          size_t *pos, char *out) {
    status_t st = get_text(p, len, pos, out, l->size - 1);
    if (st != ST_OK) {
        return st;
    }
    for (char *c = out; l->lower && *c; c++) {
        if (*c >= 'A' && *c <= 'Z') {
            *c = (char)(*c - 'A' + 'a');
        }
    }
    return l->valid(out) ? ST_OK : ST_RANGE;
}

static size_t list_payload(const list_t *l, uint8_t *r) {
    af_put16(r + AF_HOST_ALIASES_COUNT_OFFSET, *l->count);
    size_t n = AF_HOST_ALIASES_HEAD;
    for (unsigned i = 0; i < *l->count; i++) {
        n += af_put_text(r + n, list_entry(l, i));
    }
    return n;
}

static status_t set_list(const list_t *l, const uint8_t *p, size_t len) {
    if (len < AF_HOST_ALIASES_HEAD) {
        return ST_CLOSE;
    }
    unsigned count = af_get16(p + AF_HOST_ALIASES_COUNT_OFFSET);
    // An entry out of range is reported once the whole request has been
    // read, as a request too short closes the connection.
    bool range = count <= l->max;
    *l->count = range ? (uint8_t)count : 0;
    static char discard[AF_AUTHORISED_WEBSITE_MAX + 1];
    size_t pos = AF_HOST_ALIASES_HEAD;
    for (unsigned i = 0; i < count; i++) {
        char *out = i < l->max ? list_entry(l, i) : discard;
        status_t st = get_entry(l, p, len, &pos, out);
        if (st == ST_CLOSE) {
            return ST_CLOSE;
        }
        range = range && st == ST_OK;
    }
    if (pos != len) {
        return ST_CLOSE;
    }
    return range ? ST_OK : ST_RANGE;
}

// The index of the entry matching s, ignoring case, or the count.
static unsigned list_find(const list_t *l, const char *s) {
    unsigned i = 0;
    while (i < *l->count && strcasecmp(list_entry(l, i), s) != 0) {
        i++;
    }
    return i;
}

// ADD and REMOVE's one entry, the whole of p[0..len), into out.
static status_t one_entry(const list_t *l, const uint8_t *p, size_t len,
                          char *out) {
    size_t pos = 0;
    status_t st = get_entry(l, p, len, &pos, out);
    return st == ST_CLOSE || pos != len ? ST_CLOSE : st;
}

static status_t add_entry(const list_t *l, const uint8_t *p, size_t len) {
    static char s[AF_AUTHORISED_WEBSITE_MAX + 1];
    status_t st = one_entry(l, p, len, s);
    if (st != ST_OK) {
        return st;
    }
    if (list_find(l, s) < *l->count) {
        return ST_EXISTS;
    }
    if (*l->count >= l->max) {
        return ST_NO_SPACE;
    }
    strcpy(list_entry(l, *l->count), s);
    (*l->count)++;
    return ST_OK;
}

// Removes every entry matching the request's, as SET may have saved one
// twice.
static status_t remove_entry(const list_t *l, const uint8_t *p, size_t len) {
    static char s[AF_AUTHORISED_WEBSITE_MAX + 1];
    status_t st = one_entry(l, p, len, s);
    if (st != ST_OK) {
        return st;
    }
    unsigned i = list_find(l, s);
    if (i == *l->count) {
        return ST_NO_ENTRY;
    }
    do {
        memmove(list_entry(l, i), list_entry(l, i + 1),
                (*l->count - i - 1) * l->size);
        (*l->count)--;
    } while ((i = list_find(l, s)) < *l->count);
    return ST_OK;
}

static bool host_list_command(uint16_t command) {
    return command == AF_CMD_GET_HOST_ALIASES ||
           command == AF_CMD_SET_HOST_ALIASES ||
           command == AF_CMD_ADD_HOST_ALIAS ||
           command == AF_CMD_REMOVE_HOST_ALIAS;
}

// GET, SET, ADD and REMOVE of the host aliases and the authorised websites.
// ADD and REMOVE change the saved list as read, and nothing else runs between
// the read and the save.
static status_t list_command(const af_platform_t *pf, uint16_t command,
                             const uint8_t *p, size_t len, uint8_t *r,
                             size_t *out) {
    // Kept off the HTTP server task's stack.
    static af_host_aliases_t aliases;
    static af_authorised_websites_t websites;
    bool host = host_list_command(command);
    list_t l = host ? (list_t){&aliases.count, aliases.alias[0],
                               sizeof(aliases.alias[0]),
                               AF_HOST_ALIASES_MAX, af_host_alias_valid,
                               false}
                    : (list_t){&websites.count, websites.website[0],
                               sizeof(websites.website[0]),
                               AF_AUTHORISED_WEBSITES_MAX,
                               af_authorised_website_valid, true};
    memset(&aliases, 0, sizeof(aliases));
    memset(&websites, 0, sizeof(websites));
    if (command != AF_CMD_SET_HOST_ALIASES &&
        command != AF_CMD_SET_AUTHORISED_WEBSITES) {
        if (host) {
            pf->get_host_aliases(pf->ctx, &aliases);
        } else {
            pf->get_authorised_websites(pf->ctx, &websites);
        }
    }
    status_t st;
    switch (command) {
    case AF_CMD_GET_HOST_ALIASES:
    case AF_CMD_GET_AUTHORISED_WEBSITES:
        *out = list_payload(&l, r);
        return ST_OK;
    case AF_CMD_SET_HOST_ALIASES:
    case AF_CMD_SET_AUTHORISED_WEBSITES:
        st = set_list(&l, p, len);
        break;
    case AF_CMD_ADD_HOST_ALIAS:
    case AF_CMD_ADD_AUTHORISED_WEBSITE:
        st = add_entry(&l, p, len);
        break;
    default:
        st = remove_entry(&l, p, len);
        break;
    }
    if (st != ST_OK) {
        return st;
    }
    bool saved = host ? pf->set_host_aliases(pf->ctx, &aliases)
                      : pf->set_authorised_websites(pf->ctx, &websites);
    return saved ? ST_OK : ST_INTERNAL;
}

static size_t settings(const af_platform_t *pf, uint8_t *r) {
    af_settings_t s = {0};
    pf->get_settings(pf->ctx, &s);
    memset(r, 0, AF_SETTINGS_LEN);
    af_put32(r + AF_SETTINGS_BOARD_OFFSET, s.board);
    af_put16(r + AF_SETTINGS_BOOT_WINDOW_MS_OFFSET, s.boot_window_ms);
    af_put16(r + AF_SETTINGS_CHANGE_CHECK_MS_OFFSET, s.change_check_ms);
    af_put16(r + AF_SETTINGS_FLAGS_OFFSET, s.flags);
    af_put16(r + AF_SETTINGS_BOOT_WINDOW_AUTO_MS_OFFSET,
             pf->boot_window_auto(pf->ctx));
    af_put32(r + AF_SETTINGS_WIFI_RESCAN_S_OFFSET, s.wifi_rescan_s);
    af_put16(r + AF_SETTINGS_WIFI_RESCAN_DB_OFFSET, s.wifi_rescan_db);
    return AF_SETTINGS_LEN;
}

// The interfaces RECOVERY can be turned on over.
static bool recovery_allowed(af_interface_t interface) {
    return interface == AF_INTERFACE_SERIAL ||
           interface == AF_INTERFACE_AP_FIRST_SETUP ||
           interface == AF_INTERFACE_AP_BUTTON;
}

static status_t set_settings(const af_caller_t *caller,
                             const af_platform_t *pf, const uint8_t *p,
                             size_t len) {
    if (len != AF_SETTINGS_LEN) {
        return ST_CLOSE;
    }
    af_settings_t s = {
        .board = af_get32(p + AF_SETTINGS_BOARD_OFFSET),
        .boot_window_ms = af_get16(p + AF_SETTINGS_BOOT_WINDOW_MS_OFFSET),
        .change_check_ms = af_get16(p + AF_SETTINGS_CHANGE_CHECK_MS_OFFSET),
        .flags = af_get16(p + AF_SETTINGS_FLAGS_OFFSET),
        .wifi_rescan_s = af_get32(p + AF_SETTINGS_WIFI_RESCAN_S_OFFSET),
        .wifi_rescan_db = af_get16(p + AF_SETTINGS_WIFI_RESCAN_DB_OFFSET),
    };
    uint16_t reserved = af_get16(p + AF_SETTINGS_RESERVED_OFFSET);
    if (!af_boot_window_valid(s.boot_window_ms) ||
        (s.flags & ~AF_SETTING_FLAGS) != 0 ||
        !af_rescan_valid(s.wifi_rescan_s) ||
        !af_rescan_db_valid(s.wifi_rescan_db) || reserved != 0 ||
        !pf->board_valid(pf->ctx, s.board)) {
        return ST_RANGE;
    }
    af_settings_t now = {0};
    pf->get_settings(pf->ctx, &now);
    if ((s.flags & AF_SETTINGS_FLAG_RECOVERY) &&
        !(now.flags & AF_SETTINGS_FLAG_RECOVERY) &&
        !recovery_allowed(caller->interface)) {
        return ST_NOT_PERMITTED;
    }
    return pf->set_settings(pf->ctx, &s) ? ST_OK : ST_INTERNAL;
}

static status_t set_wifi_ap(const af_caller_t *caller,
                            const af_platform_t *pf, const uint8_t *p,
                            size_t len) {
    char ssid[AF_SSID_MAX + 1];
    char password[AF_WIFI_PASSWORD_MAX + 1];
    size_t pos = 0;
    status_t st = get_text(p, len, &pos, ssid, AF_SSID_MAX);
    status_t st2 = st == ST_CLOSE
                       ? ST_CLOSE
                       : get_text(p, len, &pos, password,
                                  AF_WIFI_PASSWORD_MAX);
    if (st == ST_CLOSE || st2 == ST_CLOSE || pos != len) {
        return ST_CLOSE;
    }
    if (!af_interface_ap(caller->interface)) {
        return ST_NOT_PERMITTED;
    }
    if (st != ST_OK || st2 != ST_OK || ssid[0] == '\0' ||
        strlen(password) < AF_WIFI_PASSWORD_MIN) {
        return ST_RANGE;
    }
    return pf->set_wifi_ap(pf->ctx, ssid, password) ? ST_OK : ST_INTERNAL;
}

static status_t wifi_scan(const af_platform_t *pf, const uint8_t *p,
                          size_t len, uint8_t *r, size_t *out) {
    if (len != AF_WIFI_SCAN_LEN) {
        return ST_CLOSE;
    }
    uint16_t flags = af_get16(p + AF_WIFI_SCAN_FLAGS_OFFSET);
    if ((flags & ~AF_SCAN_FLAG_START) != 0) {
        return ST_RANGE;
    }
    if (flags & AF_SCAN_FLAG_START) {
        pf->wifi_scan_start(pf->ctx);
    }
    // Kept off the HTTP server task's stack.
    static af_scan_t scan;
    memset(&scan, 0, sizeof(scan));
    pf->wifi_scan_get(pf->ctx, &scan);
    if (scan.count > AF_SCAN_MAX) {
        scan.count = AF_SCAN_MAX;
    }
    af_put16(r + AF_SCAN_STATE_OFFSET, scan.state);
    af_put16(r + AF_SCAN_COUNT_OFFSET, scan.count);
    size_t n = AF_SCAN_HEAD;
    for (unsigned i = 0; i < scan.count; i++) {
        const af_network_t *net = &scan.networks[i];
        uint8_t *e = r + n + 2;
        e[AF_NETWORK_RSSI_OFFSET] = (uint8_t)net->rssi;
        e[AF_NETWORK_SECURITY_OFFSET] = net->security;
        e[AF_NETWORK_CHANNEL_OFFSET] = net->channel;
        e[AF_NETWORK_RESERVED_OFFSET] = 0;
        size_t entry = AF_NETWORK_HEAD +
                       put_text_max(e + AF_NETWORK_HEAD, net->ssid,
                                    AF_SSID_MAX);
        af_put16(r + n, (uint16_t)entry);
        n += 2 + entry;
    }
    *out = n;
    return ST_OK;
}

static void ota_end(af_core_t *core, const af_platform_t *pf, bool abort) {
    if (abort) {
        pf->ota_abort(pf->ctx);
    }
    memset(&core->ota, 0, sizeof(core->ota));
}

static status_t ota_status(af_ota_result_t r) {
    return r == AF_OTA_INVALID ? ST_IMAGE_INVALID : ST_INTERNAL;
}

// Whether the model number in an image's first AF_IMAGE_HEAD_LEN bytes is
// this Airfrog's.
static bool image_model_ok(const af_platform_t *pf, const uint8_t *head) {
    af_hw_info_t info = {0};
    pf->get_hw_info(pf->ctx, &info);
    return af_get16(head + AF_IMAGE_MODEL_OFFSET) == info.model;
}

// Whether the image's version, in its first AF_IMAGE_HEAD_LEN bytes, is older
// than the running firmware's. A version that isn't MAJOR.MINOR.PATCH is
// older, and a running version that isn't is the oldest.
static bool image_older(const af_platform_t *pf, const uint8_t *head) {
    uint32_t image[3];
    uint32_t running[3];
    if (!af_version_parse((const char *)head + AF_IMAGE_VERSION_OFFSET,
                          AF_IMAGE_VERSION_LEN, image)) {
        return true;
    }
    af_fw_info_t info = {0};
    pf->get_fw_info(pf->ctx, &info);
    if (!af_version_parse(info.version_text, sizeof(info.version_text),
                          running)) {
        return false;
    }
    for (int i = 0; i < 3; i++) {
        if (image[i] != running[i]) {
            return image[i] < running[i];
        }
    }
    return false;
}

static status_t ota_begin(af_core_t *core, const af_caller_t *caller,
                          const af_platform_t *pf, const uint8_t *p,
                          size_t len) {
    af_ota_t *ota = &core->ota;
    const void *conn = caller->conn;
    af_ota_expire(core, pf);
    if (len != AF_OTA_BEGIN_LEN) {
        return ST_CLOSE;
    }
    if ((ota->owner != NULL && ota->owner != conn) ||
        pf->ota_pending(pf->ctx)) {
        return ST_UPDATE_IN_PROGRESS;
    }
    if (core->restarting) {
        return ST_RESTARTING;
    }
    // Kept off the HTTP server task's stack.
    static af_verify_t verify;
    af_signature_kind_t kind =
        af_verify_begin(&verify, p + AF_OTA_BEGIN_SIGNATURE_OFFSET,
                        core->keys, core->key_count);
    bool button = caller->interface == AF_INTERFACE_AP_BUTTON;
    if (kind == AF_SIGNATURE_BAD) {
        return ST_SIGNATURE_INVALID;
    }
    if (kind == AF_SIGNATURE_NONE && !button) {
        return ST_NOT_PERMITTED;
    }
    if (ota->owner == conn) {
        ota_end(core, pf, true);
    }
    uint32_t size = af_get32(p + AF_OTA_BEGIN_SIZE_OFFSET);
    if (size == 0 || size > pf->ota_slot_size(pf->ctx)) {
        return ST_RANGE;
    }
    if (!pf->ota_begin(pf->ctx, size)) {
        return ST_INTERNAL;
    }
    ota->owner = conn;
    ota->size = size;
    memcpy(ota->sha256, p + AF_OTA_BEGIN_SHA256_OFFSET, AF_SHA256_LEN);
    af_sha256_init(&ota->hash);
    ota->button = button;
    ota->signed_image = kind == AF_SIGNATURE_SIGNED;
    ota->verify = verify;
    ota->last_ms = pf->now_ms(pf->ctx);
    return ST_OK;
}

static status_t ota_write(af_core_t *core, const void *conn,
                          const af_platform_t *pf, const uint8_t *p,
                          size_t len) {
    af_ota_t *ota = &core->ota;
    af_ota_expire(core, pf);
    if (ota->owner != conn || len <= AF_OTA_WRITE_HEAD ||
        len - AF_OTA_WRITE_HEAD > AF_MAX_TRANSFER) {
        return ST_CLOSE;
    }
    const uint8_t *data = p + AF_OTA_WRITE_HEAD;
    size_t n = len - AF_OTA_WRITE_HEAD;
    uint32_t offset = af_get32(p + AF_OTA_WRITE_OFFSET_OFFSET);
    if (offset != ota->written || n > ota->size - ota->written) {
        return ST_RANGE;
    }
    // The image's first AF_IMAGE_HEAD_LEN bytes are held, whatever the write
    // sizes, until its model is known to be this Airfrog's.
    const uint8_t *rest = data;
    size_t rest_len = n;
    af_ota_result_t r = AF_OTA_OK;
    bool head_done = ota->written >= AF_IMAGE_HEAD_LEN;
    if (!head_done) {
        size_t take = AF_IMAGE_HEAD_LEN - ota->written;
        take = take < n ? take : n;
        memcpy(ota->head + ota->written, data, take);
        rest += take;
        rest_len -= take;
        head_done = ota->written + take == AF_IMAGE_HEAD_LEN;
        if (head_done) {
            if (!image_model_ok(pf, ota->head)) {
                ota_end(core, pf, true);
                return ST_IMAGE_INVALID;
            }
            if (!ota->button && image_older(pf, ota->head)) {
                ota_end(core, pf, true);
                return ST_NOT_PERMITTED;
            }
            r = pf->ota_write(pf->ctx, ota->head, AF_IMAGE_HEAD_LEN);
        }
    }
    if (r == AF_OTA_OK && head_done && rest_len > 0) {
        r = pf->ota_write(pf->ctx, rest, rest_len);
    }
    if (r != AF_OTA_OK) {
        ota_end(core, pf, true);
        return ota_status(r);
    }
    af_sha256_update(&ota->hash, data, n);
    if (ota->signed_image) {
        af_verify_update(&ota->verify, data, n);
    }
    ota->written += (uint32_t)n;
    ota->last_ms = pf->now_ms(pf->ctx);
    return ST_OK;
}

static status_t ota_finish(af_core_t *core, const void *conn,
                           const af_platform_t *pf, size_t len) {
    af_ota_t *ota = &core->ota;
    af_ota_expire(core, pf);
    if (ota->owner != conn || len != 0) {
        return ST_CLOSE;
    }
    uint8_t digest[AF_SHA256_LEN];
    af_sha256_final(&ota->hash, digest);
    // An image shorter than its head doesn't contain a model.
    if (ota->written != ota->size || ota->written < AF_IMAGE_HEAD_LEN ||
        !af_equal(digest, ota->sha256, AF_SHA256_LEN)) {
        ota_end(core, pf, true);
        return ST_IMAGE_INVALID;
    }
    if (ota->signed_image && !af_verify_end(&ota->verify)) {
        ota_end(core, pf, true);
        return ST_SIGNATURE_INVALID;
    }
    af_ota_result_t r = pf->ota_finish(pf->ctx);
    ota_end(core, pf, false);
    return r == AF_OTA_OK ? ST_OK : ota_status(r);
}

static status_t restart(af_core_t *core, const af_platform_t *pf,
                        const uint8_t *p, size_t len,
                        af_command_result_t *result) {
    if (len != AF_RESTART_LEN) {
        return ST_CLOSE;
    }
    uint16_t mode = af_get16(p + AF_RESTART_MODE_OFFSET);
    uint16_t reserved = af_get16(p + AF_RESTART_RESERVED_OFFSET);
    uint32_t timeout_ms = af_get32(p + AF_RESTART_TIMEOUT_MS_OFFSET);
    if (mode > AF_RESTART_MODE_IMMEDIATE || reserved != 0) {
        return ST_RANGE;
    }
    if (mode == AF_RESTART_MODE_IMMEDIATE) {
        result->after = AF_AFTER_RESTART;
        return ST_OK;
    }
    if (timeout_ms > AF_RESTART_TIMEOUT_MAX_MS) {
        return ST_RANGE;
    }
    if (core->ota.owner != NULL || pf->ota_pending(pf->ctx)) {
        return ST_UPDATE_IN_PROGRESS;
    }
    core->restarting = true;
    result->after = AF_AFTER_RESTART_GRACEFUL;
    result->restart_ms =
        timeout_ms ? timeout_ms : AF_RESTART_TIMEOUT_DEFAULT_MS;
    return ST_OK;
}

static status_t set_status_led(const af_platform_t *pf, const uint8_t *p,
                               size_t len) {
    if (len != AF_SET_STATUS_LED_LEN) {
        return ST_CLOSE;
    }
    uint16_t mode = af_get16(p + AF_SET_STATUS_LED_MODE_OFFSET);
    if (mode > AF_STATUS_LED_MODE_ON) {
        return ST_RANGE;
    }
    pf->status_led_set(pf->ctx, mode);
    return ST_OK;
}

bool af_rgb_valid(uint16_t flags, uint32_t count) {
    uint16_t all = AF_RGB_FLAG_CURRENT | AF_RGB_FLAG_BOOT;
    return flags != 0 && (flags & ~all) == 0 && count >= 1 &&
           count <= AF_RGB_MAX;
}

void af_rgb_boot_parse(const uint8_t *blob, size_t len, uint8_t *colours,
                       uint16_t *count) {
    memset(colours, 0, AF_RGB_COLOUR_LEN);
    *count = 1;
    if (len < 1 || blob[0] < 1 || blob[0] > AF_RGB_MAX ||
        len != 1 + (size_t)blob[0] * AF_RGB_COLOUR_LEN) {
        return;
    }
    memcpy(colours, blob + 1, len - 1);
    *count = blob[0];
}

static size_t put_colours(uint8_t *p, uint16_t count, const uint8_t *colours) {
    af_put16(p, count);
    memcpy(p + 2, colours, (size_t)count * AF_RGB_COLOUR_LEN);
    return 2 + (size_t)count * AF_RGB_COLOUR_LEN;
}

static size_t get_rgb(const af_platform_t *pf, uint8_t *r) {
    // Kept off the HTTP server task's stack.
    static af_rgb_t rgb;
    memset(&rgb, 0, sizeof(rgb));
    pf->rgb_get(pf->ctx, &rgb);
    af_put16(r + AF_RGB_MAX_COUNT_OFFSET, AF_RGB_MAX);
    size_t n = AF_RGB_COUNT_OFFSET;
    n += put_colours(r + n, rgb.count, rgb.colours[0]);
    n += put_colours(r + n, rgb.boot_count, rgb.boot[0]);
    return n;
}

// The boot colours are stored first, so a failure leaves the current
// colours as they were.
static status_t set_rgb(const af_platform_t *pf, const uint8_t *p,
                        size_t len) {
    if (len < AF_SET_RGB_HEAD) {
        return ST_CLOSE;
    }
    uint16_t flags = af_get16(p + AF_SET_RGB_FLAGS_OFFSET);
    uint16_t count = af_get16(p + AF_SET_RGB_COUNT_OFFSET);
    if (len != AF_SET_RGB_HEAD + (size_t)count * AF_RGB_COLOUR_LEN) {
        return ST_CLOSE;
    }
    if (!af_rgb_valid(flags, count)) {
        return ST_RANGE;
    }
    const uint8_t *colours = p + AF_SET_RGB_HEAD;
    if (flags & AF_RGB_FLAG_BOOT) {
        af_err_t err = pf->rgb_save_boot(pf->ctx, colours, count);
        if (err == AF_ERR_NO_SPACE) {
            return ST_NO_SPACE;
        }
        if (err != 0) {
            return ST_INTERNAL;
        }
    }
    if (flags & AF_RGB_FLAG_CURRENT) {
        pf->rgb_set(pf->ctx, colours, count);
    }
    return ST_OK;
}

void af_command_closed(af_core_t *core, const void *conn,
                       const af_platform_t *pf) {
    if (core->ota.owner == conn) {
        ota_end(core, pf, true);
    }
}

bool af_ota_expire(af_core_t *core, const af_platform_t *pf) {
    af_ota_t *ota = &core->ota;
    if (ota->owner == NULL || !ota->button || pf->button_running(pf->ctx) ||
        pf->now_ms(pf->ctx) - ota->last_ms < AF_INSTALL_MS) {
        return false;
    }
    ota_end(core, pf, true);
    return true;
}

void af_command(af_core_t *core, const af_caller_t *caller,
                const af_platform_t *pf, const uint8_t *req, size_t len,
                uint8_t *reply, af_command_result_t *result) {
    const void *conn = caller->conn;
    const uint8_t *p = req + AF_AIRFROG_CMD_HEAD;
    size_t n = len - AF_AIRFROG_CMD_HEAD;
    uint16_t command = af_get16(req + AF_AIRFROG_CMD_COMMAND_OFFSET);
    status_t st = ST_OK;
    memset(result, 0, sizeof(*result));
    if (command >= AF_CMD_GET_EXTENSIONS &&
        command <= AF_CMD_GET_EXTENSION_METADATA) {
        pf->extension(pf->ctx, core, caller, command, p, n, result);
        return;
    }

    switch (command) {
    case AF_CMD_GET_HW_INFO:
    case AF_CMD_GET_FW_INFO:
    case AF_CMD_GET_WIFI_STA:
    case AF_CMD_GET_WIFI_AP:
    case AF_CMD_GET_HOSTNAME:
    case AF_CMD_GET_HOST_ALIASES:
    case AF_CMD_GET_AUTHORISED_WEBSITES:
    case AF_CMD_GET_PIN_MAP:
    case AF_CMD_GET_SETTINGS:
    case AF_CMD_WIFI_AP_STOP:
    case AF_CMD_RESTART_CANCEL:
    case AF_CMD_GET_BOARDS:
    case AF_CMD_GET_STATUS_LED:
    case AF_CMD_LOCATE:
    case AF_CMD_GET_RGB:
        if (n != 0) {
            st = ST_CLOSE;
        }
        break;
    default:
        break;
    }
    if (st == ST_CLOSE) {
        result->close = true;
        return;
    }

    switch (command) {
    case AF_CMD_GET_HW_INFO:
        result->len = hw_info(pf, reply);
        break;
    case AF_CMD_GET_FW_INFO:
        result->len = fw_info(pf, reply);
        break;
    case AF_CMD_GET_WIFI_STA:
        result->len = wifi_sta(pf, reply);
        break;
    case AF_CMD_GET_WIFI_AP:
        result->len = wifi_ap(pf, reply);
        break;
    case AF_CMD_SET_WIFI_STA:
        st = set_wifi(core, caller, pf, p, n);
        result->after = AF_AFTER_NETWORK;
        break;
    case AF_CMD_SET_WIFI_AP:
        st = set_wifi_ap(caller, pf, p, n);
        result->after = AF_AFTER_AP;
        break;
    case AF_CMD_SET_PASSWORD:
        st = set_password(core, caller, pf, p, n);
        result->after = AF_AFTER_PASSWORD;
        break;
    case AF_CMD_GET_HOSTNAME: {
        char name[AF_HOSTNAME_IN_USE_MAX + 1] = "";
        char configured[AF_HOSTNAME_MAX + 1] = "";
        pf->get_hostname(pf->ctx, name, configured);
        result->len = af_put_text(reply, name);
        result->len += af_put_text(reply + result->len, configured);
        break;
    }
    case AF_CMD_LOOKUP_HOSTNAME:
        st = lookup_hostname(pf, p, n, reply, &result->len);
        break;
    case AF_CMD_SET_HOSTNAME:
        st = set_hostname(pf, p, n);
        result->after = AF_AFTER_NETWORK;
        break;
    case AF_CMD_GET_HOST_ALIASES:
    case AF_CMD_SET_HOST_ALIASES:
    case AF_CMD_ADD_HOST_ALIAS:
    case AF_CMD_REMOVE_HOST_ALIAS:
    case AF_CMD_GET_AUTHORISED_WEBSITES:
    case AF_CMD_SET_AUTHORISED_WEBSITES:
    case AF_CMD_ADD_AUTHORISED_WEBSITE:
    case AF_CMD_REMOVE_AUTHORISED_WEBSITE:
        st = list_command(pf, command, p, n, reply, &result->len);
        break;
    case AF_CMD_GET_PIN_MAP:
        result->len = pf->get_pin_map(pf->ctx, reply);
        break;
    case AF_CMD_GET_SETTINGS:
        result->len = settings(pf, reply);
        break;
    case AF_CMD_SET_SETTINGS:
        st = set_settings(caller, pf, p, n);
        break;
    case AF_CMD_OTA_BEGIN:
        st = ota_begin(core, caller, pf, p, n);
        break;
    case AF_CMD_OTA_WRITE:
        st = ota_write(core, conn, pf, p, n);
        break;
    case AF_CMD_OTA_FINISH:
        st = ota_finish(core, conn, pf, n);
        result->after = AF_AFTER_RESTART;
        break;
    case AF_CMD_WIFI_SCAN:
        st = wifi_scan(pf, p, n, reply, &result->len);
        break;
    case AF_CMD_WIFI_AP_STOP:
        pf->wifi_ap_stop(pf->ctx);
        break;
    case AF_CMD_RESTART:
        st = restart(core, pf, p, n, result);
        break;
    case AF_CMD_RESTART_CANCEL:
        core->restarting = false;
        result->after = AF_AFTER_RESTART_CANCEL;
        break;
    case AF_CMD_GET_BOARDS:
        result->len = pf->get_boards(pf->ctx, reply);
        break;
    case AF_CMD_GET_STATUS_LED:
        af_put16(reply + AF_STATUS_LED_MODE_OFFSET,
                 pf->status_led_get(pf->ctx));
        result->len = AF_STATUS_LED_LEN;
        break;
    case AF_CMD_SET_STATUS_LED:
        st = set_status_led(pf, p, n);
        break;
    case AF_CMD_LOCATE:
        pf->locate(pf->ctx);
        break;
    case AF_CMD_GET_RGB:
        result->len = get_rgb(pf, reply);
        break;
    case AF_CMD_SET_RGB:
        st = set_rgb(pf, p, n);
        break;
    case AF_CMD_OTA_CONFIRM:
        if (n != 0) {
            st = ST_CLOSE;
        } else if (!pf->ota_confirm(pf->ctx)) {
            st = ST_INTERNAL;
        }
        break;
    default:
        st = ST_CLOSE;
        break;
    }
    if (st == ST_CLOSE) {
        result->close = true;
    } else if (st == ST_RANGE) {
        result->error = AF_ERR_OUT_OF_RANGE;
    } else if (st == ST_INTERNAL) {
        result->error = AF_ERR_INTERNAL_ERROR;
    } else if (st == ST_UPDATE_IN_PROGRESS) {
        result->error = AF_ERR_UPDATE_IN_PROGRESS;
    } else if (st == ST_IMAGE_INVALID) {
        result->error = AF_ERR_IMAGE_INVALID;
    } else if (st == ST_RESTARTING) {
        result->error = AF_ERR_RESTARTING;
    } else if (st == ST_EXISTS) {
        result->error = AF_ERR_EXISTS;
    } else if (st == ST_NO_ENTRY) {
        result->error = AF_ERR_NO_ENTRY;
    } else if (st == ST_NO_SPACE) {
        result->error = AF_ERR_NO_SPACE;
    } else if (st == ST_NOT_PERMITTED) {
        result->error = AF_ERR_NOT_PERMITTED;
    } else if (st == ST_SIGNATURE_INVALID) {
        result->error = AF_ERR_SIGNATURE_INVALID;
    }
    if (st != ST_OK) {
        result->after = AF_AFTER_NOTHING;
        result->len = 0;
        result->restart_ms = 0;
    }
}
