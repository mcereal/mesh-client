#include "mesh/core/config.h"

#include "inkwell/base/env.h"
#include "inkwell/base/log.h"
#include "inkwell/base/text.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct mesh_app_config mesh_app_config_default(void) {
    struct mesh_app_config config;
    config.run_mode = MESH_APP_RUN_SINGLE_POLL;
    config.idle_timeout_ms = 1000;
    config.enable_ble = true;
    config.preferred_ble_device[0] = '\0';
    config.enable_serial = true;
    config.preferred_serial_device[0] = '\0';
    /*
     * On by default, like the other two, and idle until a host is configured: an enabled
     * transport with nothing to connect to costs one status string and no sockets, where a
     * transport off by default would mean MESHCLIENT_TCP_HOST silently doing nothing.
     */
    config.enable_tcp = true;
    config.preferred_tcp_host[0] = '\0';
    config.ui_control_path[0] = '\0';
    /* A program of its own: no firmware around it supplying a radio or a panel. */
    config.host_link = NULL;
    config.host_ui = NULL;
    return config;
}

static void lowercase(char *buffer) {
    for (; *buffer != '\0'; ++buffer) {
        *buffer = (char)tolower((unsigned char)*buffer);
    }
}

/* DISABLE_<X>, under the application's environment prefix: truthy turns the transport off, so
   the flag is the negation of the `enable_*` field it lands in.

   `suffix` is a suffix, not a whole name - inkwell_env_bool() puts MESHCLIENT_ on the front. It is
   named for that, because passing the whole name reads perfectly well, compiles, and asks for
   MESHCLIENT_MESHCLIENT_DISABLE_BLE. */
static void apply_disable_override(const char *suffix, const char *label, bool *enabled) {
    *enabled = !inkwell_env_bool(suffix, label, !*enabled);
}

void mesh_app_config_apply_env_overrides(struct mesh_app_config *config) {
    if (config == NULL) {
        return;
    }

    const char *run_mode_env = getenv("MESHCLIENT_RUN_MODE");
    if (run_mode_env != NULL && run_mode_env[0] != '\0') {
        char mode[32];
        inkwell_str_copy(mode, sizeof mode, run_mode_env);
        lowercase(mode);
        if (strcmp(mode, "foreground") == 0) {
            config->run_mode = MESH_APP_RUN_FOREGROUND;
        } else if (strcmp(mode, "single_poll") == 0) {
            config->run_mode = MESH_APP_RUN_SINGLE_POLL;
        } else {
            inkwell_log_warn("config", "Unknown run mode '%s', using default", run_mode_env);
        }
    } else {
        /* An inkos app is the interactive client, as the pak's launcher makes it with -f: the
           inkos session sets INKOS_APP_ID in every app it starts, and passes no arguments. */
        const char *inkos_app = getenv("INKOS_APP_ID");
        if (inkos_app != NULL && inkos_app[0] != '\0') {
            config->run_mode = MESH_APP_RUN_FOREGROUND;
        }
    }

    config->idle_timeout_ms =
        (int)inkwell_env_int("IDLE_TIMEOUT_MS", INT_MIN, INT_MAX, config->idle_timeout_ms);

    apply_disable_override("DISABLE_BLE", "BLE", &config->enable_ble);
    apply_disable_override("DISABLE_SERIAL", "serial", &config->enable_serial);
    apply_disable_override("DISABLE_TCP", "network", &config->enable_tcp);

    const char *preferred_env = getenv("MESHCLIENT_PREFERRED_BLE_DEVICE");
    if (preferred_env != NULL) {
        inkwell_str_copy(config->preferred_ble_device, sizeof config->preferred_ble_device,
                         preferred_env);
    }

    const char *preferred_serial_env = getenv("MESHCLIENT_PREFERRED_SERIAL_DEVICE");
    if (preferred_serial_env != NULL) {
        inkwell_str_copy(config->preferred_serial_device, sizeof config->preferred_serial_device,
                         preferred_serial_env);
    }

    /* Named for what it is rather than MESHCLIENT_PREFERRED_TCP_DEVICE: the other two pick one
       of several things the client found, and this one *is* the link - there is nothing to
       prefer it over. */
    const char *tcp_host_env = getenv("MESHCLIENT_TCP_HOST");
    if (tcp_host_env != NULL) {
        inkwell_str_copy(config->preferred_tcp_host, sizeof config->preferred_tcp_host,
                         tcp_host_env);
    }

    const char *ui_control_env = getenv("MESHCLIENT_UI_CONTROL");
    if (ui_control_env != NULL && strlen(ui_control_env) >= sizeof config->ui_control_path) {
        /* Not cut short: a truncated path is a socket somewhere nobody is looking. */
        inkwell_log_warn("config", "MESHCLIENT_UI_CONTROL is longer than %zu bytes; ignored",
                         sizeof config->ui_control_path - 1U);
    } else if (ui_control_env != NULL) {
        inkwell_str_copy(config->ui_control_path, sizeof config->ui_control_path, ui_control_env);
    }
}
