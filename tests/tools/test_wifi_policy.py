#!/usr/bin/env python3
"""Exercise the ESP Wi-Fi boot and persistence policy with driver spies."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
source = (ROOT / "src/app/app_wifi.c").read_text()


def function(signature):
    start = source.index(signature + "\n{")
    end = source.index("\n}", start) + 2
    return source[start:end]


fixture = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "app_wifi.h"
#define CONFIG_APP_WIFI_ENABLE 1
#define ESP_LOGI(...) ((void)0)
#define WIFI_MODE_APSTA 3
enum { WIFI_REASON_MIC_FAILURE=14, WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT=15,
       WIFI_REASON_AUTH_FAIL=202, WIFI_REASON_HANDSHAKE_TIMEOUT=204 };

static app_wifi_config_t s_config;
static bool s_config_loaded, s_persistence_failed, persist_ok, connect_ok;
static unsigned ap_starts, sta_attempts, driver_modes, persisted;
static void load_config_once(void) { s_config_loaded = true; }
static bool validate_ssid(const char *value) { return value[0] != '\0'; }
static bool validate_password(const char *value) { return strlen(value) <= 63; }
static bool validate_channel(uint8_t channel) { return channel >= 1 && channel <= 13; }
static bool persist_config(const app_wifi_config_t *candidate) { persisted++; return persist_ok; }
static bool set_driver_mode(int mode) { assert(mode == WIFI_MODE_APSTA); driver_modes++; return true; }
static bool prompt_credentials_and_connect(void) { return false; }
bool app_wifi_start_ap_configured(const char *ssid, const char *password, uint8_t channel, bool persist)
{
    assert(!persist);
    ap_starts++;
    return true;
}
bool app_wifi_connect(const char *ssid, const char *password, bool persist)
{
    assert(!persist);
    sta_attempts++;
    return connect_ok;
}
'''
tests = r'''
int main(void)
{
    s_config = (app_wifi_config_t){
        .sta_ssid="saved station", .ap_ssid="saved AP", .ap_password="test-password",
        .ap_channel=6, .ap_max_connections=4, .preferred_mode=APP_WIFI_MODE_OFF
    };
    assert(wifi_start_locked() && s_config_loaded && sta_attempts == 0 && ap_starts == 0);
    s_config.preferred_mode = APP_WIFI_MODE_AP;
    assert(wifi_start_locked() && ap_starts == 1 && sta_attempts == 0);
    s_config.preferred_mode = APP_WIFI_MODE_APSTA;
    assert(wifi_start_locked() && ap_starts == 2 && sta_attempts == 1 && driver_modes == 1);
    s_config.preferred_mode = APP_WIFI_MODE_STA;
    connect_ok = true;
    assert(wifi_start_locked() && ap_starts == 2 && sta_attempts == 2);
    connect_ok = false;
    assert(wifi_start_locked() && ap_starts == 3 && sta_attempts == 3);

    assert(disconnect_reason_indicates_password(WIFI_REASON_AUTH_FAIL));
    assert(disconnect_reason_indicates_password(WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT));
    assert(!disconnect_reason_indicates_password(0));

    app_wifi_config_t candidate = s_config;
    strcpy(candidate.sta_ssid, "candidate");
    assert(!wifi_set_config_locked(&candidate, true) && s_persistence_failed);
    assert(strcmp(s_config.sta_ssid, "saved station") == 0);
    persist_ok = true;
    assert(wifi_set_config_locked(&candidate, true) && !s_persistence_failed);
    assert(strcmp(s_config.sta_ssid, "candidate") == 0 && persisted == 2);
    puts("Wi-Fi boot-mode and persistence failure tests passed");
}
'''
with tempfile.TemporaryDirectory() as directory:
    path = Path(directory)
    test = path / "wifi.c"
    exe = path / "wifi"
    signatures = (
        "static bool disconnect_reason_indicates_password(uint8_t reason)",
        "static bool wifi_set_config_locked(const app_wifi_config_t *config, bool persist)",
        "static bool wifi_start_locked(void)",
    )
    test.write_text("\n".join((fixture, *(function(signature) for signature in signatures), tests)))
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-I", str(ROOT / "src/app"), str(test), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
