/* Host HCI backend configuration.
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "miband_hci_backend.h"

static bool backend_number(const char *text, unsigned maximum, unsigned *out)
{
    char *end;
    unsigned long number;

    if (!g_ascii_isdigit(text[0])) {
        return false;
    }
    errno = 0;
    number = strtoul(text, &end, 0);
    if (errno || end == text || *end || number > maximum) {
        return false;
    }
    *out = number;
    return true;
}

/* "<ipv4>:<port>" or "[<ipv6>]:<port>"; numeric hosts only, port 0 = any. */
static bool virtual_listen(const char *text, MiBandHciBackendConfig *config)
{
    const char *colon = strrchr(text, ':');
    g_autofree char *host = NULL;
    bool bracketed = text[0] == '[';

    if (!colon || !backend_number(colon + 1, 65535, &config->listen_port) ||
        (colon[1] == '0' && colon[2])) {
        return false;
    }
    if (bracketed && (colon < text + 2 || colon[-1] != ']')) {
        return false;
    }
    host = bracketed ? g_strndup(text + 1, colon - text - 2)
                     : g_strndup(text, colon - text);
    if (!!strchr(host, ':') != bracketed || strchr(host, '%') ||
        !g_hostname_is_ip_address(host)) {
        return false;
    }
    config->listen_host = g_steal_pointer(&host);
    return true;
}

bool miband_hci_backend_parse(const char *spec, MiBandHciBackendConfig *config,
                              Error **errp)
{
    char *separator;

    *config = (MiBandHciBackendConfig) { .kind = MIBAND_HCI_SYNTHETIC };
    if (!spec || !strcmp(spec, "synthetic") || !strcmp(spec, "none")) {
        return true;
    }
    if (g_str_has_prefix(spec, "virtual-h4:")) {
        const char *addr = spec + strlen("virtual-h4:");
        const char *at = strchr(addr, '@');
        if ((at ? at - addr : strlen(addr)) != 17) {
            error_setg(errp, "virtual H4 requires a device address");
            return false;
        }
        for (unsigned i = 0; i < 17; i++) {
            if (i % 3 == 2 ? addr[i] != ':' : !g_ascii_isxdigit(addr[i])) {
                error_setg(errp, "invalid virtual H4 device address");
                return false;
            }
        }
        if (at && !virtual_listen(at + 1, config)) {
            error_setg(errp, "invalid virtual H4 listen address %s", at + 1);
            return false;
        }
        config->kind = MIBAND_HCI_VIRTUAL;
        config->dual_mode = true;
        config->path = g_strndup(addr, 17);
        return true;
    }
    if (g_str_has_prefix(spec, "serial:") ||
        g_str_has_prefix(spec, "serial-btdm:")) {
        config->kind = MIBAND_HCI_SERIAL;
        config->dual_mode = g_str_has_prefix(spec, "serial-btdm:");
        config->path = g_strdup(strchr(spec, ':') + 1);
        config->baud = 115200;
        separator = strrchr(config->path, '@');
        if (!separator) {
            separator = strrchr(config->path, ',');
        }
        if (separator) {
            *separator++ = '\0';
            if (!backend_number(separator, UINT_MAX, &config->baud) ||
                !config->baud) {
                error_setg(errp, "miband BT serial invalid baud=%s", separator);
                return false;
            }
        }
        if (!config->path[0]) {
            error_setg(errp, "miband BT serial path is empty");
            return false;
        }
        return true;
    }
    if (!strcmp(spec, "host-hci") || g_str_has_prefix(spec, "host-hci:")) {
        config->kind = MIBAND_HCI_LINUX_RAW;
        if (spec[8] && !backend_number(spec + 9, 0xffff, &config->device)) {
            error_setg(errp, "miband BT invalid host HCI device=%s", spec + 9);
            return false;
        }
        return true;
    }
    if (g_str_has_prefix(spec, "host-bridge:") ||
        g_str_has_prefix(spec, "host-bridge-v2:")) {
        if (g_str_has_prefix(spec, "host-bridge-v2:") &&
            !strchr(spec, '|')) {
            error_setg(errp, "authenticated HCI bridge requires a session");
            return false;
        }
        config->kind = MIBAND_HCI_PROXY;
        config->dual_mode = true;
        config->path = g_strdup(strchr(spec, ':') + 1);
        if (!config->path[0]) {
            error_setg(errp, "miband BT host bridge endpoint is empty");
            return false;
        }
        return true;
    }
    error_setg(errp, "miband BT unknown backend=%s", spec);
    return false;
}

void miband_hci_backend_clear(MiBandHciBackendConfig *config)
{
    g_clear_pointer(&config->path, g_free);
    g_clear_pointer(&config->listen_host, g_free);
}
