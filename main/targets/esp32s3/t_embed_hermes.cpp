#include "t_embed_apps.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "hg/app.hpp"
#include "hg/protocol.hpp"
#include "nvs.h"
#include "nvs_flash.h"
#include "t_embed_hermes_audio.h"
#include "t_embed_hermes_transport.h"
#include "t_embed_gesture.h"
#include "t_embed_ui.h"

namespace {

constexpr char kTag[] = "t_embed_hermes";
constexpr size_t kUsbLineBytes = 512;
constexpr int64_t kPromptArmUs = 600000;
constexpr int64_t kNoExpiry = 0;
constexpr int kNetworkBackoffMs[] = {1000, 2000, 4000, 8000, 15000, 30000};

void secure_zero(void *memory, size_t size) {
    volatile uint8_t *bytes = static_cast<volatile uint8_t *>(memory);
    while (size--) *bytes++ = 0;
}

void wipe(std::string &value) {
    secure_zero(value.data(), value.size());
    value.clear();
}

class HermesSystem final : public hg::System {
public:
    uint32_t now_ms() override {
        return static_cast<uint32_t>(esp_timer_get_time() / 1000);
    }

    void random_bytes(uint8_t *out, size_t len) override {
        esp_fill_random(out, len);
    }

    void log(hg::LogLevel level, std::string_view message) override {
        std::string line(message);
        switch (level) {
            case hg::LogLevel::Debug: ESP_LOGD(kTag, "%s", line.c_str()); break;
            case hg::LogLevel::Info: ESP_LOGI(kTag, "%s", line.c_str()); break;
            case hg::LogLevel::Warn: ESP_LOGW(kTag, "%s", line.c_str()); break;
            case hg::LogLevel::Error: ESP_LOGE(kTag, "%s", line.c_str()); break;
        }
    }
};

class HermesStorage final : public hg::Storage {
public:
    bool initialize() {
        last_error_ = nvs_flash_init();
        ready_ = last_error_ == ESP_OK;
        if (!ready_) ESP_LOGE(kTag, "NVS unavailable: %s; storage was not erased", esp_err_to_name(last_error_));
        return ready_;
    }

    bool ready() const { return ready_; }
    esp_err_t last_error() const { return last_error_; }
    bool read_failed() const override {
        return last_error_ != ESP_OK && last_error_ != ESP_ERR_NVS_NOT_FOUND;
    }

    std::optional<std::string> get(std::string_view key) override {
        nvs_handle_t handle;
        std::string name(key);
        esp_err_t error = open(name, NVS_READONLY, &handle);
        if (error != ESP_OK) return std::nullopt;

        size_t size = 0;
        error = nvs_get_str(handle, name.c_str(), nullptr, &size);
        if (error == ESP_ERR_NVS_NOT_FOUND) {
            last_error_ = ESP_OK;
            nvs_close(handle);
            return std::nullopt;
        }
        if (error != ESP_OK || size == 0 || size > 1024) {
            if (error == ESP_OK) error = ESP_ERR_INVALID_SIZE;
            last_error_ = error;
            nvs_close(handle);
            return std::nullopt;
        }

        std::string value(size, '\0');
        error = nvs_get_str(handle, name.c_str(), value.data(), &size);
        nvs_close(handle);
        if (error != ESP_OK) {
            last_error_ = error;
            return std::nullopt;
        }
        value.resize(size ? size - 1 : 0);
        last_error_ = ESP_OK;
        return value;
    }

    void set(std::string_view key, std::string_view value) override {
        nvs_handle_t handle;
        std::string name(key);
        std::string stored(value);
        esp_err_t error = open(name, NVS_READWRITE, &handle);
        if (error != ESP_OK) {
            wipe(stored);
            return;
        }
        error = nvs_set_str(handle, name.c_str(), stored.c_str());
        if (error == ESP_OK) error = nvs_commit(handle);
        nvs_close(handle);
        wipe(stored);
        last_error_ = error;
    }

    bool set_wifi(std::string_view ssid, std::string_view password, bool fallback = false) {
        std::string ssid_copy(ssid);
        std::string password_copy(password);
        const char *ssid_key = fallback ? "wifi2_ssid" : "wifi_ssid";
        const char *password_key = fallback ? "wifi2_pass" : "wifi_pass";
        nvs_handle_t handle;
        esp_err_t error = open(ssid_key, NVS_READWRITE, &handle);
        if (error == ESP_OK) {
            error = nvs_set_str(handle, ssid_key, ssid_copy.c_str());
            if (error == ESP_OK) error = nvs_set_str(handle, password_key, password_copy.c_str());
            if (error == ESP_OK) error = nvs_commit(handle);
            nvs_close(handle);
        }
        wipe(ssid_copy);
        wipe(password_copy);
        last_error_ = error;
        return error == ESP_OK;
    }

    static constexpr size_t kMaxServers = 8;
    static constexpr size_t kMaxServerNameBytes = 24;

    static void server_key(size_t slot, char (&key)[8]) {
        std::snprintf(key, sizeof(key), "srv%u", static_cast<unsigned>(slot));
    }

    static void server_identity_keys(size_t slot, uint8_t gen,
                                     char (&key_name)[12], char (&tok_name)[12]) {
        if (slot >= 1 && slot <= kMaxServers) {
            std::snprintf(key_name, sizeof(key_name), gen ? "srv%u_key1" : "srv%u_key",
                          static_cast<unsigned>(slot));
            std::snprintf(tok_name, sizeof(tok_name), gen ? "srv%u_tok1" : "srv%u_tok",
                          static_cast<unsigned>(slot));
        } else {
            std::snprintf(key_name, sizeof(key_name), "device_key");
            std::snprintf(tok_name, sizeof(tok_name), "token");
        }
    }

    static void server_identity_keys(size_t slot, char (&key_name)[12], char (&tok_name)[12]) {
        server_identity_keys(slot, 0u, key_name, tok_name);
    }

    bool erase_legacy_identity() {
        nvs_handle_t handle;
        esp_err_t error = open("device_key", NVS_READWRITE, &handle);
        if (error == ESP_OK) {
            // Erase and commit device_key and token BEFORE removing leg_srv so surviving
            // credentials can never become unbound and claimable by another gateway.
            esp_err_t e1 = nvs_erase_key(handle, "device_key");
            if (e1 == ESP_ERR_NVS_NOT_FOUND) e1 = ESP_OK;
            esp_err_t e2 = nvs_erase_key(handle, "token");
            if (e2 == ESP_ERR_NVS_NOT_FOUND) e2 = ESP_OK;
            error = e1 != ESP_OK ? e1 : e2;
            if (error == ESP_OK) error = nvs_commit(handle);
            if (error == ESP_OK) {
                esp_err_t e3 = nvs_erase_key(handle, "leg_srv");
                if (e3 == ESP_ERR_NVS_NOT_FOUND) e3 = ESP_OK;
                error = e3;
                if (error == ESP_OK) error = nvs_commit(handle);
            }
            nvs_close(handle);
        }
        last_error_ = error;
        return error == ESP_OK;
    }

    bool ensure_legacy_bound(std::string_view url) {
        if (url.empty() || url.size() > 255) return true;
        auto legacy_key = get("device_key");
        if (!legacy_key && read_failed()) return false;
        auto legacy_tok = get("token");
        if (!legacy_tok && read_failed()) {
            if (legacy_key) wipe(*legacy_key);
            return false;
        }
        bool has_legacy = (legacy_key && !legacy_key->empty()) ||
                          (legacy_tok && !legacy_tok->empty());
        if (legacy_key) wipe(*legacy_key);
        if (legacy_tok) wipe(*legacy_tok);
        if (!has_legacy) {
            auto stale = get("leg_srv");
            if (!stale && read_failed()) return false;
            if (stale && !stale->empty()) {
                wipe(*stale);
                erase("leg_srv");
                if (last_error_ != ESP_OK) return false;
            }
            return true;
        }
        auto bound = get("leg_srv");
        if (!bound && read_failed()) return false;
        if (bound && !bound->empty()) {
            wipe(*bound);
            return true;
        }
        if (bound) wipe(*bound);
        set("leg_srv", url);
        return last_error_ == ESP_OK;
    }

    bool persist_active_server(std::string_view target_url) {
        auto prev = get("server");
        if (!prev && read_failed()) return false;
        bool bound_ok = true;
        if (prev && !prev->empty()) {
            bound_ok = ensure_legacy_bound(*prev);
        } else {
            auto legacy_key = get("device_key");
            if (!legacy_key && read_failed()) bound_ok = false;
            auto legacy_tok = bound_ok ? get("token") : std::nullopt;
            if (bound_ok && !legacy_tok && read_failed()) bound_ok = false;
            bool has_legacy = (legacy_key && !legacy_key->empty()) ||
                              (legacy_tok && !legacy_tok->empty());
            if (legacy_key) wipe(*legacy_key);
            if (legacy_tok) wipe(*legacy_tok);
            if (bound_ok && has_legacy) {
                auto owner = get("leg_srv");
                if (!owner && read_failed()) bound_ok = false;
                else if (!owner || owner->empty()) bound_ok = erase_legacy_identity();
                if (owner) wipe(*owner);
            }
        }
        if (prev) wipe(*prev);
        if (!bound_ok) return false;
        set("server", target_url);
        return last_error_ == ESP_OK;
    }

    bool clear_persisted_server_if(std::string_view retired_url) {
        if (retired_url.empty()) return true;
        auto persisted = get("server");
        if (!persisted && read_failed()) return false;
        bool matches = persisted && *persisted == retired_url;
        if (persisted) wipe(*persisted);
        if (!matches) return true;
        erase("server");
        return last_error_ == ESP_OK;
    }

    bool erase_legacy_identity_if_owner(std::string_view retired_url) {
        if (retired_url.empty()) return true;
        auto owner = get("leg_srv");
        if (!owner && read_failed()) return false;
        bool matches = owner && *owner == retired_url;
        if (owner) wipe(*owner);
        if (!matches) return true;
        return erase_legacy_identity();
    }

    bool save_single_server(std::string_view url) {
        auto previous = get("server");
        if (!previous && read_failed()) return false;
        bool server_changed = !previous || previous->empty() || *previous != url;
        if (previous) wipe(*previous);
        auto legacy_owner = get("leg_srv");
        if (!legacy_owner && read_failed()) return false;
        bool owner_matches = legacy_owner && !legacy_owner->empty() && *legacy_owner == url;
        bool owner_mismatch = legacy_owner && !legacy_owner->empty() && *legacy_owner != url;
        if (legacy_owner) wipe(*legacy_owner);
        // Bind any unbound legacy credentials to the previous URL and commit `server` BEFORE
        // retiring old credentials so a failed URL write preserves the previous pairing.
        if (!persist_active_server(url)) return false;
        if (!owner_matches && (server_changed || owner_mismatch)) {
            (void)erase_legacy_identity();
        }
        return true;
    }

    enum class LegacyBind : uint8_t { Matches, Mismatch, StorageError };

    LegacyBind bind_legacy_identity(std::string_view url) {
        if (url.empty() || url.size() > 255) return LegacyBind::Matches;
        auto legacy_key = get("device_key");
        if (!legacy_key && read_failed()) return LegacyBind::StorageError;
        auto legacy_tok = get("token");
        if (!legacy_tok && read_failed()) {
            if (legacy_key) wipe(*legacy_key);
            return LegacyBind::StorageError;
        }
        bool has_legacy = (legacy_key && !legacy_key->empty()) ||
                          (legacy_tok && !legacy_tok->empty());
        if (legacy_key) wipe(*legacy_key);
        if (legacy_tok) wipe(*legacy_tok);
        if (!has_legacy) {
            auto stale = get("leg_srv");
            if (!stale && read_failed()) return LegacyBind::StorageError;
            if (stale && !stale->empty()) {
                bool same = *stale == url;
                wipe(*stale);
                if (!same) {
                    erase("leg_srv");
                    if (last_error_ != ESP_OK) return LegacyBind::StorageError;
                }
            }
            return LegacyBind::Matches;
        }
        auto bound = get("leg_srv");
        if (!bound && read_failed()) return LegacyBind::StorageError;
        if (bound && !bound->empty()) {
            bool matches = *bound == url;
            wipe(*bound);
            return matches ? LegacyBind::Matches : LegacyBind::Mismatch;
        }
        if (bound) wipe(*bound);
        // Only bind unowned legacy credentials against the verified persisted `server` URL.
        auto persisted = get("server");
        if (!persisted && read_failed()) return LegacyBind::StorageError;
        bool persisted_matches = persisted && *persisted == url;
        if (persisted) wipe(*persisted);
        if (!persisted_matches) return LegacyBind::Mismatch;
        set("leg_srv", url);
        return last_error_ == ESP_OK ? LegacyBind::Matches : LegacyBind::StorageError;
    }

    bool migrate_legacy_identity(size_t slot, std::string_view target_url) {
        if (slot < 1 || slot > kMaxServers || target_url.empty()) {
            last_error_ = ESP_ERR_INVALID_ARG;
            return false;
        }
        std::string slot_name, slot_url;
        uint8_t gen = 0;
        bool found = get_server_slot(slot, slot_name, slot_url, gen);
        bool slot_matches = found && slot_url == target_url;
        wipe(slot_url);
        if (!slot_matches) return false;
        char key_name[12], tok_name[12];
        server_identity_keys(slot, gen, key_name, tok_name);
        auto legacy_key = get("device_key");
        if (!legacy_key && last_error_ != ESP_OK && last_error_ != ESP_ERR_NVS_NOT_FOUND)
            return false;
        auto legacy_tok = get("token");
        if (!legacy_tok && last_error_ != ESP_OK && last_error_ != ESP_ERR_NVS_NOT_FOUND) {
            if (legacy_key) wipe(*legacy_key);
            return false;
        }
        bool has_legacy_key = legacy_key && !legacy_key->empty();
        bool has_legacy_tok = legacy_tok && !legacy_tok->empty();
        if (!has_legacy_key && !has_legacy_tok) {
            if (legacy_key) wipe(*legacy_key);
            if (legacy_tok) wipe(*legacy_tok);
            return true;
        }
        auto existing_key = get(key_name);
        if (!existing_key && last_error_ != ESP_OK && last_error_ != ESP_ERR_NVS_NOT_FOUND) {
            if (legacy_key) wipe(*legacy_key);
            if (legacy_tok) wipe(*legacy_tok);
            return false;
        }
        // If the slot already has its own distinct key, do not overwrite it.
        // If existing_key matches legacy_key, a previous migration was interrupted before
        // finishing token copy / legacy cleanup, so continue and finish it.
        if (existing_key && !existing_key->empty() &&
            (!has_legacy_key || *existing_key != *legacy_key)) {
            wipe(*existing_key);
            if (legacy_key) wipe(*legacy_key);
            if (legacy_tok) wipe(*legacy_tok);
            return true;
        }
        if (existing_key) wipe(*existing_key);
        auto bound = get("leg_srv");
        if (!bound || *bound != target_url) {
            if (legacy_key) wipe(*legacy_key);
            if (legacy_tok) wipe(*legacy_tok);
            if (bound) wipe(*bound);
            return false;
        }
        wipe(*bound);
        nvs_handle_t handle;
        esp_err_t error = open(key_name, NVS_READWRITE, &handle);
        bool copied = false;
        if (error == ESP_OK) {
            if (has_legacy_tok) {
                error = nvs_set_str(handle, tok_name, legacy_tok->c_str());
            }
            if (error == ESP_OK && has_legacy_key) {
                error = nvs_set_str(handle, key_name, legacy_key->c_str());
            }
            if (error == ESP_OK) error = nvs_commit(handle);
            copied = (error == ESP_OK);
            if (copied) {
                // Destination credentials are now committed; attempt legacy cleanup
                // (erasing device_key/token BEFORE leg_srv). Even if cleanup fails,
                // return true so the caller activates the committed slot credentials
                // instead of falling back to partially-erased legacy keys.
                esp_err_t e1 = nvs_erase_key(handle, "device_key");
                if (e1 == ESP_ERR_NVS_NOT_FOUND) e1 = ESP_OK;
                esp_err_t e2 = nvs_erase_key(handle, "token");
                if (e2 == ESP_ERR_NVS_NOT_FOUND) e2 = ESP_OK;
                esp_err_t ce = e1 != ESP_OK ? e1 : e2;
                if (ce == ESP_OK) ce = nvs_commit(handle);
                if (ce == ESP_OK) {
                    esp_err_t e3 = nvs_erase_key(handle, "leg_srv");
                    if (e3 == ESP_ERR_NVS_NOT_FOUND) e3 = ESP_OK;
                    ce = e3;
                    if (ce == ESP_OK) ce = nvs_commit(handle);
                }
                if (ce != ESP_OK) error = ce;
            }
            nvs_close(handle);
        }
        if (legacy_key) wipe(*legacy_key);
        if (legacy_tok) wipe(*legacy_tok);
        last_error_ = error;
        return copied;
    }

    bool set_server_slot(size_t slot, std::string_view name, std::string_view url) {
        if (slot < 1 || slot > kMaxServers || name.empty() ||
            name.size() > kMaxServerNameBytes || url.empty() || url.size() > 255 ||
            name.find('\n') != std::string_view::npos ||
            url.find('\n') != std::string_view::npos) {
            last_error_ = ESP_ERR_INVALID_ARG;
            return false;
        }
        std::string old_name, old_url;
        uint8_t old_gen = 0;
        bool had_slot = get_server_slot(slot, old_name, old_url, old_gen);
        // Only treat a slot as empty on confirmed not-found (get() maps key-not-found to ESP_OK,
        // and open() reports ESP_ERR_NVS_NOT_FOUND before the namespace exists); abort on read
        // or parse errors so live credentials behind an unreadable record are never erased.
        if (!had_slot && last_error_ != ESP_OK && last_error_ != ESP_ERR_NVS_NOT_FOUND) {
            wipe(old_url);
            return false;
        }
        bool same_url = had_slot && old_url == url;
        wipe(old_url);
        uint8_t next_gen = same_url ? old_gen : (had_slot ? static_cast<uint8_t>(old_gen ^ 1u) : 0u);
        char key[8], next_key[12], next_tok[12], old_key[12], old_tok[12];
        server_key(slot, key);
        server_identity_keys(slot, next_gen, next_key, next_tok);
        server_identity_keys(slot, old_gen, old_key, old_tok);
        std::string record;
        record.reserve(name.size() + 1 + url.size() + 2);
        record.append(name);
        record.push_back('\n');
        record.append(url);
        record.push_back('\n');
        record.push_back(next_gen ? '1' : '0');
        nvs_handle_t handle;
        esp_err_t error = open(key, NVS_READWRITE, &handle);
        if (error == ESP_OK) {
            // Prepare clean credential keys for next_gen BEFORE writing srvN:
            // - For a new slot, wipe both generations to clear any orphaned credentials.
            // - For URL replacement, wipe only the inactive next_gen so a failed srvN write
            //   leaves the existing URL and old_gen pairing completely intact.
            if (!same_url) {
                esp_err_t e1 = nvs_erase_key(handle, next_key);
                if (e1 == ESP_ERR_NVS_NOT_FOUND) e1 = ESP_OK;
                esp_err_t e2 = nvs_erase_key(handle, next_tok);
                if (e2 == ESP_ERR_NVS_NOT_FOUND) e2 = ESP_OK;
                error = e1 != ESP_OK ? e1 : e2;
                if (error == ESP_OK && !had_slot) {
                    char alt_key[12], alt_tok[12];
                    server_identity_keys(slot, 1u, alt_key, alt_tok);
                    esp_err_t e3 = nvs_erase_key(handle, alt_key);
                    if (e3 == ESP_ERR_NVS_NOT_FOUND) e3 = ESP_OK;
                    esp_err_t e4 = nvs_erase_key(handle, alt_tok);
                    if (e4 == ESP_ERR_NVS_NOT_FOUND) e4 = ESP_OK;
                    error = e3 != ESP_OK ? e3 : e4;
                }
                if (error == ESP_OK) error = nvs_commit(handle);
            }
            if (error == ESP_OK) error = nvs_set_str(handle, key, record.c_str());
            if (error == ESP_OK) error = nvs_commit(handle);
            if (error == ESP_OK && had_slot && !same_url) {
                // Best-effort cleanup of retired old_gen credentials after atomic cutover.
                (void)nvs_erase_key(handle, old_key);
                (void)nvs_erase_key(handle, old_tok);
                (void)nvs_commit(handle);
            }
            nvs_close(handle);
        }
        wipe(record);
        last_error_ = error;
        return error == ESP_OK;
    }

    bool erase_all_board_data() {
        bool ok = true;
        for (size_t slot = 1; slot <= kMaxServers; ++slot) ok = erase_server_slot(slot) && ok;
        ok = erase_legacy_identity() && ok;
        auto erase_key = [this, &ok](std::string_view k) {
            erase(k);
            if (last_error_ != ESP_OK) ok = false;
        };
        erase_key("wifi2_ssid");
        erase_key("wifi2_pass");
        erase_key("voice_reply");
        erase_key("text_size");
        return ok;
    }

    bool erase_server_slot(size_t slot) {
        if (slot < 1 || slot > kMaxServers) {
            last_error_ = ESP_ERR_INVALID_ARG;
            return false;
        }
        char key[8], k0[12], t0[12], k1[12], t1[12];
        server_key(slot, key);
        server_identity_keys(slot, 0u, k0, t0);
        server_identity_keys(slot, 1u, k1, t1);
        nvs_handle_t handle;
        esp_err_t error = open(key, NVS_READWRITE, &handle);
        if (error == ESP_OK) {
            // Erase and commit all credentials BEFORE removing srvN so power loss cannot leave
            // orphaned credentials behind a deleted slot record.
            esp_err_t e1 = nvs_erase_key(handle, k0);
            if (e1 == ESP_ERR_NVS_NOT_FOUND) e1 = ESP_OK;
            esp_err_t e2 = nvs_erase_key(handle, t0);
            if (e2 == ESP_ERR_NVS_NOT_FOUND) e2 = ESP_OK;
            esp_err_t e3 = nvs_erase_key(handle, k1);
            if (e3 == ESP_ERR_NVS_NOT_FOUND) e3 = ESP_OK;
            esp_err_t e4 = nvs_erase_key(handle, t1);
            if (e4 == ESP_ERR_NVS_NOT_FOUND) e4 = ESP_OK;
            error = e1 != ESP_OK ? e1 : (e2 != ESP_OK ? e2 : (e3 != ESP_OK ? e3 : e4));
            if (error == ESP_OK) error = nvs_commit(handle);
            if (error == ESP_OK) {
                esp_err_t e0 = nvs_erase_key(handle, key);
                if (e0 == ESP_ERR_NVS_NOT_FOUND) e0 = ESP_OK;
                error = e0;
                if (error == ESP_OK) error = nvs_commit(handle);
            }
            nvs_close(handle);
        }
        last_error_ = error;
        return error == ESP_OK;
    }

    bool get_server_slot(size_t slot, std::string &name, std::string &url, uint8_t &identity_gen) {
        name.clear();
        url.clear();
        identity_gen = 0;
        if (slot < 1 || slot > kMaxServers) {
            last_error_ = ESP_ERR_INVALID_ARG;
            return false;
        }
        char key[8];
        server_key(slot, key);
        auto record = get(key);
        if (!record) return false;
        size_t sep = record->find('\n');
        if (sep == std::string::npos || sep == 0 || sep > kMaxServerNameBytes) {
            wipe(*record);
            last_error_ = ESP_ERR_INVALID_STATE;
            return false;
        }
        size_t sep2 = record->find('\n', sep + 1);
        size_t url_len = sep2 == std::string::npos ? (record->size() - sep - 1) : (sep2 - sep - 1);
        if (url_len == 0 || url_len > 255) {
            wipe(*record);
            last_error_ = ESP_ERR_INVALID_STATE;
            return false;
        }
        uint8_t parsed_gen = 0;
        if (sep2 != std::string::npos) {
            if (record->size() != sep2 + 2 ||
                ((*record)[sep2 + 1] != '0' && (*record)[sep2 + 1] != '1')) {
                wipe(*record);
                last_error_ = ESP_ERR_INVALID_STATE;
                return false;
            }
            parsed_gen = (*record)[sep2 + 1] == '1' ? 1u : 0u;
        }
        name.assign(*record, 0, sep);
        url.assign(*record, sep + 1, url_len);
        identity_gen = parsed_gen;
        wipe(*record);
        return true;
    }

    bool get_server_slot(size_t slot, std::string &name, std::string &url) {
        uint8_t gen = 0;
        return get_server_slot(slot, name, url, gen);
    }

    void erase(std::string_view key) override {
        nvs_handle_t handle;
        std::string name(key);
        esp_err_t error = open(name, NVS_READWRITE, &handle);
        if (error != ESP_OK) return;
        error = nvs_erase_key(handle, name.c_str());
        if (error == ESP_ERR_NVS_NOT_FOUND) error = ESP_OK;
        if (error == ESP_OK) error = nvs_commit(handle);
        nvs_close(handle);
        last_error_ = error;
    }

private:
    esp_err_t open(const std::string &name, nvs_open_mode_t mode, nvs_handle_t *handle) {
        if (!ready_) {
            last_error_ = ESP_ERR_INVALID_STATE;
            return last_error_;
        }
        if (name.empty() || name.size() > 15) {
            last_error_ = ESP_ERR_NVS_INVALID_NAME;
            return last_error_;
        }
        esp_err_t error = nvs_open("hgadget", mode, handle);
        if (error != ESP_OK) last_error_ = error;
        return error;
    }

    bool ready_ = false;
    esp_err_t last_error_ = ESP_ERR_INVALID_STATE;
};

class HermesDisplay final : public hg::Display {
public:
    HermesDisplay() {
        pixels_ = static_cast<uint16_t *>(heap_caps_calloc(
            320u * 170u, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }

    ~HermesDisplay() override { heap_caps_free(pixels_); }

    bool ready() const { return pixels_ != nullptr; }
    hg::DisplayInfo info() const override {
        return {320, 170, true, false, false};
    }
    uint16_t *framebuffer() override { return pixels_; }
    void flush(uint16_t y0, uint16_t y1) override {
        t_embed_ui_display_flush(pixels_, y0, y1);
    }

private:
    uint16_t *pixels_ = nullptr;
};

struct NetworkEvent {
    bool up;
    uint16_t reason;
    int8_t rssi;
    char detail[48];
};

class HermesWifi {
public:
    explicit HermesWifi(QueueHandle_t events) : events_(events) {}

    ~HermesWifi() { secure_zero(configs_, sizeof(configs_)); }

    bool start(std::string_view ssid, std::string_view password,
               std::string_view fallback_ssid = {}, std::string_view fallback_password = {}) {
        if (ssid.empty() || ssid.size() > 32 || password.size() > 63 ||
            fallback_ssid.size() > 32 || fallback_password.size() > 63) {
            last_error_ = ESP_ERR_INVALID_ARG;
            return false;
        }

        esp_err_t error = esp_netif_init();
        if (error != ESP_OK && error != ESP_ERR_INVALID_STATE) return fail(error);
        error = esp_event_loop_create_default();
        if (error != ESP_OK && error != ESP_ERR_INVALID_STATE) return fail(error);
        netif_ = esp_netif_create_default_wifi_sta();
        if (!netif_) return fail(ESP_ERR_NO_MEM);

        wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
        error = esp_wifi_init(&init);
        if (error != ESP_OK) return fail(error);
        error = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
            &HermesWifi::event_handler, this, &wifi_handler_);
        if (error != ESP_OK) return fail(error);
        error = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
            &HermesWifi::event_handler, this, &ip_handler_);
        if (error != ESP_OK) return fail(error);

        std::memcpy(configs_[0].sta.ssid, ssid.data(), ssid.size());
        std::memcpy(configs_[0].sta.password, password.data(), password.size());
        fallback_configured_ = !fallback_ssid.empty();
        if (fallback_configured_) {
            std::memcpy(configs_[1].sta.ssid, fallback_ssid.data(), fallback_ssid.size());
            std::memcpy(configs_[1].sta.password, fallback_password.data(), fallback_password.size());
        }
        error = esp_wifi_set_storage(WIFI_STORAGE_RAM);
        if (error == ESP_OK) error = esp_wifi_set_mode(WIFI_MODE_STA);
        if (error == ESP_OK) error = esp_wifi_set_config(WIFI_IF_STA, &configs_[0]);
        if (error == ESP_OK) error = esp_wifi_start();
        if (error == ESP_OK) error = esp_wifi_set_ps(WIFI_PS_NONE);
        if (error == ESP_OK) error = esp_wifi_connect();
        if (error != ESP_OK) return fail(error);

        initialized_ = true;
        return true;
    }

    bool initialized() const { return initialized_; }
    esp_err_t last_error() const { return last_error_; }
    bool using_fallback() const { return active_profile_ != 0; }
    bool automatic() const { return automatic_; }
    bool fallback_configured() const { return fallback_configured_; }

    bool choose_network(size_t profile, bool automatic, uint32_t now) {
        if (!initialized_ || profile > 1 || (profile == 1 && !fallback_configured_)) {
            last_error_ = ESP_ERR_INVALID_ARG;
            return false;
        }
        esp_err_t error = esp_wifi_disconnect();
        if (error != ESP_OK && error != ESP_ERR_WIFI_NOT_CONNECT) {
            last_error_ = error;
            return false;
        }
        automatic_ = automatic;
        requested_profile_ = static_cast<int>(profile);
        backoff_index_ = 0;
        schedule_retry(now);
        last_error_ = ESP_OK;
        return true;
    }

    bool connect_retry_due(uint32_t now) const {
        return initialized_ && retry_at_ms_ != 0 &&
               static_cast<int32_t>(now - retry_at_ms_) >= 0;
    }

    void retry(uint32_t now) {
        if (!initialized_) return;
        retry_at_ms_ = 0;
        if (requested_profile_ >= 0) {
            active_profile_ = static_cast<size_t>(requested_profile_);
            requested_profile_ = -1;
        } else if (automatic_ && fallback_configured_) {
            active_profile_ ^= 1;
        }
        esp_err_t error = esp_wifi_set_config(WIFI_IF_STA, &configs_[active_profile_]);
        if (error == ESP_OK) error = esp_wifi_connect();
        last_error_ = error;
        if (error != ESP_OK) {
            ESP_LOGW(kTag, "Wi-Fi reconnect request failed: %s", esp_err_to_name(error));
            schedule_retry(now);
        }
    }

    void connected() {
        last_error_ = ESP_OK;
        backoff_index_ = 0;
        retry_at_ms_ = 0;
    }

    void disconnected(uint32_t now) { schedule_retry(now); }

private:
    static void event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
        auto *self = static_cast<HermesWifi *>(arg);
        if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
            auto *event = static_cast<wifi_event_sta_disconnected_t *>(data);
            uint16_t reason = event ? event->reason : 0;
            char detail[48];
            int8_t rssi = event ? event->rssi : 0;
            std::snprintf(detail, sizeof(detail), "Wi-Fi disconnected (reason %u, %d dBm)",
                          static_cast<unsigned>(reason), static_cast<int>(rssi));
            self->enqueue(false, detail, reason, rssi);
        } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
            self->enqueue(true, "Wi-Fi connected");
        }
    }

    void enqueue(bool up, const char *detail, uint16_t reason = 0, int8_t rssi = 0) {
        if (!events_) return;
        NetworkEvent event{};
        event.up = up;
        event.reason = reason;
        event.rssi = rssi;
        std::snprintf(event.detail, sizeof(event.detail), "%s", detail);
        (void)xQueueSend(events_, &event, 0);
    }

    bool fail(esp_err_t error) {
        last_error_ = error;
        ESP_LOGE(kTag, "Wi-Fi initialization failed: %s", esp_err_to_name(error));
        return false;
    }

    void schedule_retry(uint32_t now) {
        const size_t last = sizeof(kNetworkBackoffMs) / sizeof(kNetworkBackoffMs[0]) - 1;
        size_t index = std::min(backoff_index_, last);
        retry_at_ms_ = now + static_cast<uint32_t>(kNetworkBackoffMs[index]);
        if (backoff_index_ < last) backoff_index_++;
    }

    QueueHandle_t events_ = nullptr;
    wifi_config_t configs_[2]{};
    esp_netif_t *netif_ = nullptr;
    esp_event_handler_instance_t wifi_handler_ = nullptr;
    esp_event_handler_instance_t ip_handler_ = nullptr;
    uint32_t retry_at_ms_ = 0;
    size_t backoff_index_ = 0;
    size_t active_profile_ = 0;
    int requested_profile_ = -1;
    esp_err_t last_error_ = ESP_OK;
    bool initialized_ = false;
    bool fallback_configured_ = false;
    bool automatic_ = true;
};

enum class LocalView : uint8_t { None, ActionMenu, NewSessionConfirm, ReplyAudio, Volume, WifiNetwork, ServerSelect, Prompt };

struct ServerSlot {
    unsigned slot = 0;
    uint8_t identity_gen = 0;
    std::string name;
    std::string url;
    std::string menu_label;
};

std::string format_server_menu_label(std::string_view name, bool active) {
    std::string out;
    out.reserve(name.size() + (active ? 9u : 0u));
    for (unsigned char ch : name) {
        if (ch >= 'a' && ch <= 'z') ch = static_cast<unsigned char>(ch - 'a' + 'A');
        bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                  ch == ' ' || ch == '-' || ch == '=' || ch == '.' ||
                  ch == ',' || ch == ':' || ch == '!' || ch == '?' ||
                  ch == '/' || ch == '%' || ch == '+' || ch == '\'';
        out.push_back(ok ? static_cast<char>(ch) : ' ');
    }
    if (active) out += " - ACTIVE";
    return out;
}

struct PromptGuard {
    bool active = false;
    bool expired = false;
    bool answered = false;
    bool send_failed = false;
    int64_t opened_at_us = 0;
    int64_t expires_at_us = kNoExpiry;
    std::string id;
    std::string last_answered_id;
};

bool parse_quoted(std::string_view line, size_t &cursor, size_t max_bytes,
                  std::string &value) {
    while (cursor < line.size() && (line[cursor] == ' ' || line[cursor] == '\t')) cursor++;
    if (cursor >= line.size() || line[cursor++] != '"') return false;
    value.clear();
    bool closed = false;
    while (cursor < line.size()) {
        char ch = line[cursor++];
        if (ch == '"') { closed = true; break; }
        if (ch == '\\') {
            if (cursor >= line.size()) return false;
            ch = line[cursor++];
            if (ch != '"' && ch != '\\') return false;
        }
        if (static_cast<unsigned char>(ch) < 0x20u || value.size() == max_bytes) return false;
        value.push_back(ch);
    }
    while (cursor < line.size() && (line[cursor] == ' ' || line[cursor] == '\t')) cursor++;
    return closed;
}

bool has_prefix(std::string_view value, std::string_view prefix) {
    return value.size() >= prefix.size() && value.substr(0, prefix.size()) == prefix;
}

bool valid_server_url(std::string_view url) {
    size_t authority = 0;
    if (has_prefix(url, "wss://")) authority = 6;
    else if (has_prefix(url, "ws://")) authority = 5;
    else return false;
    if (url.size() <= authority || url[authority] == '/') return false;
    for (unsigned char ch : url) {
        if (ch <= 0x20u || ch == '"' || ch == '\\') return false;
    }
    return url.size() <= 255;
}

bool valid_server_name(std::string_view name) {
    if (name.empty() || name.size() > HermesStorage::kMaxServerNameBytes) return false;
    bool has_visible = false;
    for (unsigned char ch : name) {
        if (ch < 0x20u || ch > 0x7eu || ch == '"' || ch == '\\' || ch == ',') return false;
        if (ch != ' ') has_visible = true;
    }
    return has_visible;
}

class HermesRunner {
public:
    void run() {
        nvs_ready_ = storage_.initialize();
        usb_ready_ = init_usb();
        if (!usb_ready_) ESP_LOGE(kTag, "native USB Serial/JTAG unavailable");

        audio_.initialize();
        if (audio_.microphone_status() != ESP_OK)
            ESP_LOGE(kTag, "microphone unavailable: %s", esp_err_to_name(audio_.microphone_status()));
        if (audio_.speaker_status() != ESP_OK)
            ESP_LOGW(kTag, "speaker unavailable: %s", esp_err_to_name(audio_.speaker_status()));
        if (!display_.ready()) {
            ESP_LOGE(kTag, "Hermes framebuffer allocation failed");
            return_to_launcher_overlay("DISPLAY MEMORY ERROR");
            process_launcher_error();
            return;
        }

        net_events_ = xQueueCreate(8, sizeof(NetworkEvent));
        if (!net_events_) ESP_LOGE(kTag, "network event queue allocation failed");
        wifi_ = std::make_unique<HermesWifi>(net_events_);

        transport_ready_ = transport_.begin();
        if (!transport_ready_) ESP_LOGE(kTag, "WebSocket transport initialization failed");

        hg::DeviceProfile profile;
        profile.board = "T-Embed ESP32-S3R8";
        profile.firmware = "local";
        profile.default_name = "T-Embed";
        profile.has_cancel_button = false;
        profile.has_scroll_buttons = true;
        profile.touch_screen = false;
        profile.talk_label = "HOLD KNOB";
        profile.cancel_label = "MENU";
        profile.mic_rate = 16000;
        profile.speaker_rate = 16000;

        hg::Hal hal;
        hal.system = &system_;
        hal.transport = &transport_;
        hal.storage = &storage_;
        hal.display = display_.ready() ? &display_ : nullptr;
        hal.mic = audio_.microphone_status() == ESP_OK ? &audio_ : nullptr;
        hal.speaker = audio_.speaker_ready() ? &audio_ : nullptr;
        hal.updater = nullptr;

        hg::App app(hal, std::move(profile));
        app.on_diag = [this](hg::json::Value &report) {
            report.set("nvs_ready", nvs_ready_)
                  .set("usb_ready", usb_ready_)
                  .set("websocket_ready", transport_ready_)
                  .set("mic_ready", audio_.microphone_status() == ESP_OK)
                  .set("mic_error", esp_err_to_name(audio_.microphone_status()))
                  .set("speaker_ready", audio_.speaker_status() == ESP_OK)
                  .set("speaker_error", esp_err_to_name(audio_.speaker_status()))
                  .set("internal_free", static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)))
                  .set("internal_largest", static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)))
                  .set("psram_free", static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
        };
        app.on_factory_reset = [this]() { return storage_.erase_all_board_data(); };
        load_text_size(app);
        load_voice_reply(app);
        load_servers(app, true);
        app.begin();
        transport_.set_text_observer(&HermesRunner::observe_text, this);

        auto ssid_value = storage_.get("wifi_ssid");
        auto password_value = storage_.get("wifi_pass");
        std::string ssid = ssid_value.value_or("");
        std::string password = password_value.value_or("");
        auto fallback_ssid = storage_.get("wifi2_ssid");
        auto fallback_password = storage_.get("wifi2_pass");
        bool wifi_started = nvs_ready_ && net_events_ && wifi_->start(ssid, password,
            fallback_ssid ? std::string_view(*fallback_ssid) : std::string_view{},
            fallback_password ? std::string_view(*fallback_password) : std::string_view{});
        wipe(ssid);
        wipe(password);
        if (ssid_value) wipe(*ssid_value);
        if (password_value) wipe(*password_value);
        if (fallback_ssid) wipe(*fallback_ssid);
        if (fallback_password) wipe(*fallback_password);
        if (!wifi_started) {
            const char *detail = nvs_ready_ ? "Configure Wi-Fi with USB" : "NVS unavailable; configuration cannot be saved";
            app.on_network(false, detail);
        }

        for (;;) {
            transport_.poll(app);
            poll_network(app);
            update_prompt_expiry();
            app.tick();
            synchronize_view(app);

            bool restart_requested = false;
            if (usb_ready_) poll_usb(app, restart_requested);
            if (restart_requested) restart_to_launcher(app);

            // Apply messages already queued before sampling a fresh physical press.
            if (transport_.poll(app) != 0) {
                update_prompt_expiry();
                app.tick();
                synchronize_view(app);
            }

            t_embed_input_event_t input{};
            t_embed_input_context_t context = input_context(app);
            uint32_t hold_ms = input_hold_ms(context, app);
            t_embed_ui_poll_input(context, hold_ms, &input);
            handle_input(app, input);

            app.tick();
            update_prompt_expiry();
            synchronize_view(app);
            render_local_view(app);
            pump_microphone(app);
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }

private:
    static void observe_text(void *context, std::string_view text) {
        static_cast<HermesRunner *>(context)->inspect_text(text);
    }

    void inspect_text(std::string_view text) {
        hg::json::Value message;
        if (!hg::json::parse(text, message) || !message.is_object()) return;
        const std::string &type = message["type"].as_string();
        if (type == "prompt") {
            const std::string &id = message["id"].as_string();
            if (id.empty()) return;
            if (prompt_.active && prompt_.id == id) return;

            prompt_.active = true;
            prompt_.expired = false;
            prompt_.answered = id == prompt_.last_answered_id;
            prompt_.send_failed = false;
            prompt_.id = id;
            prompt_.opened_at_us = esp_timer_get_time();
            prompt_.expires_at_us = kNoExpiry;
            double ttl_s = message["ttl_s"].as_number(0);
            if (std::isfinite(ttl_s) && ttl_s > 0) {
                const double max_ttl_us = 2147483647000.0;
                double ttl_us = std::min(ttl_s * 1000000.0, max_ttl_us);
                prompt_.expires_at_us = prompt_.opened_at_us + static_cast<int64_t>(ttl_us);
            }
            view_prompt_id_.clear();
        } else if (type == "prompt.close") {
            const std::string &id = message["id"].as_string();
            if (prompt_.active && (id.empty() || id == prompt_.id)) clear_prompt_guard();
        }
    }

    void clear_prompt_guard() {
        prompt_.active = false;
        prompt_.expired = false;
        prompt_.answered = false;
        prompt_.send_failed = false;
        prompt_.opened_at_us = 0;
        prompt_.expires_at_us = kNoExpiry;
        prompt_.id.clear();
        view_prompt_id_.clear();
        answer_view_ = false;
        prompt_arming_notice_ = false;
        prompt_scroll_ = 0;
        prompt_selection_ = 0;
    }

    void update_prompt_expiry() {
        int64_t now = esp_timer_get_time();
        if (prompt_.active && prompt_.expires_at_us != kNoExpiry &&
            now >= prompt_.expires_at_us)
            prompt_.expired = true;
        if (prompt_arming_notice_ && now >= prompt_.opened_at_us + kPromptArmUs)
            prompt_arming_notice_ = false;
    }

    void synchronize_view(hg::App &app) {
        hg::Screen screen = app.screen();
        if (prompt_.active && !app.online() && screen != hg::Screen::Listening) {
            clear_prompt_guard();
        }
        if (prompt_.active && screen == hg::Screen::Prompt) {
            if (local_view_ != LocalView::Prompt || view_prompt_id_ != prompt_.id) {
                local_view_ = LocalView::Prompt;
                view_prompt_id_ = prompt_.id;
                prompt_scroll_ = 0;
                prompt_selection_ = 0;
                answer_view_ = false;
            }
        } else if (local_view_ == LocalView::Prompt &&
                   (!prompt_.active || screen != hg::Screen::Prompt)) {
            local_view_ = LocalView::None;
            answer_view_ = false;
        }

        if (local_view_ == LocalView::ActionMenu &&
            action_menu_online_ != (app.online() && app.paired()))
            open_action_menu(app);
    }

    t_embed_input_context_t input_context(const hg::App &app) const {
        if (local_view_ == LocalView::ActionMenu ||
            local_view_ == LocalView::NewSessionConfirm ||
            local_view_ == LocalView::ReplyAudio ||
            local_view_ == LocalView::Volume ||
            local_view_ == LocalView::WifiNetwork ||
            local_view_ == LocalView::ServerSelect)
            return T_EMBED_INPUT_HERMES_MENU;
        if (local_view_ == LocalView::Prompt && app.screen() == hg::Screen::Prompt)
            return T_EMBED_INPUT_HERMES_PROMPT;
        switch (app.screen()) {
            case hg::Screen::Listening: return T_EMBED_INPUT_HERMES_LISTENING;
            case hg::Screen::Ready:
            case hg::Screen::Thinking:
            case hg::Screen::Responding:
            case hg::Screen::Card:
            case hg::Screen::Image:
                return app.online() && app.paired() ? T_EMBED_INPUT_HERMES_ACTIVE
                                                    : T_EMBED_INPUT_HERMES_OFFLINE;
            default: return T_EMBED_INPUT_HERMES_OFFLINE;
        }
    }

    uint32_t input_hold_ms(t_embed_input_context_t context, const hg::App &) const {
        if (context == T_EMBED_INPUT_HERMES_ACTIVE) return 300;
        if (context == T_EMBED_INPUT_HERMES_PROMPT) return 300;
        if (context == T_EMBED_INPUT_HERMES_LISTENING) return 0;
        if (context == T_EMBED_INPUT_HERMES_MENU) return 800;
        return 800;
    }

    void handle_input(hg::App &app, const t_embed_input_event_t &input) {
        if (local_view_ == LocalView::Prompt && app.screen() == hg::Screen::Prompt) {
            handle_prompt_input(app, input);
            return;
        }
        if (local_view_ == LocalView::ActionMenu ||
            local_view_ == LocalView::NewSessionConfirm ||
            local_view_ == LocalView::ReplyAudio ||
            local_view_ == LocalView::Volume ||
            local_view_ == LocalView::WifiNetwork ||
            local_view_ == LocalView::ServerSelect) {
            handle_menu_input(app, input);
            return;
        }

        if (input.hold && input.press_context == T_EMBED_INPUT_HERMES_ACTIVE &&
            app.online() && app.paired() && !prompt_.active) {
            if (app.screen() == hg::Screen::Thinking || app.screen() == hg::Screen::Responding) {
                audio_.abort();
                app.on_button(hg::Button::Cancel, true);
                app.on_button(hg::Button::Cancel, false);
            }
            app.on_button(hg::Button::Talk, true);
            ptt_active_ = app.screen() == hg::Screen::Listening;
        }

        if (input.detents != 0 && app.screen() == hg::Screen::Listening) {
            audio_.stop();
            audio_.abort();
            app.on_button(hg::Button::Cancel, true);
            app.on_button(hg::Button::Cancel, false);
            ptt_active_ = false;
            return;
        }

        if (input.released && ptt_active_ &&
            input.press_context == T_EMBED_INPUT_HERMES_ACTIVE) {
            app.on_button(hg::Button::Talk, false);
            ptt_active_ = false;
        }

        if (input.detents != 0 && app.screen() != hg::Screen::Listening) {
            send_scroll(app, input.detents);
        }

        if (input.short_click &&
            (input.press_context == T_EMBED_INPUT_HERMES_ACTIVE ||
             input.press_context == T_EMBED_INPUT_HERMES_OFFLINE) &&
            !prompt_.active) {
            open_action_menu(app);
        }
    }

    void handle_prompt_input(hg::App &app, const t_embed_input_event_t &input) {
        if (input.press_context != T_EMBED_INPUT_HERMES_PROMPT ||
            (input.detents == 0 && !input.short_click) ||
            prompt_.answered || prompt_.expired)
            return;

        if (!answer_view_) {
            if (input.detents != 0) {
                unsigned max_scroll = t_embed_ui_prompt_max_scroll(app.model().detail.c_str());
                int64_t next = static_cast<int64_t>(prompt_scroll_) + input.detents;
                prompt_scroll_ = static_cast<unsigned>(std::max<int64_t>(0,
                    std::min<int64_t>(max_scroll, next)));
            }
            if (input.short_click) {
                answer_view_ = true;
                prompt_selection_ = 0;  // Deny is always the initial choice.
                if (esp_timer_get_time() < prompt_.opened_at_us + kPromptArmUs)
                    prompt_arming_notice_ = true;
            }
            return;
        }

        if (input.detents != 0)
            prompt_selection_ = t_embed_menu_move(prompt_selection_, input.detents, 2u);
        if (!input.short_click) return;

        const size_t polled = transport_.poll(app);
        if (polled >= t_embed::HermesTransport::kEventQueueDepth) return;
        int64_t now = esp_timer_get_time();
        bool armed = input.pressed_at_us >= prompt_.opened_at_us + kPromptArmUs;
        bool not_expired = prompt_.expires_at_us == kNoExpiry || now < prompt_.expires_at_us;
        if (!app.online() || !app.paired() || !prompt_.active ||
            prompt_.id != view_prompt_id_ || !armed || !not_expired) {
            if (!not_expired) prompt_.expired = true;
            return;
        }

        prompt_.last_answered_id = prompt_.id;
        prompt_.answered = true;
        hg::json::Value reply = hg::proto::message("prompt.reply");
        reply.set("id", prompt_.id).set("answer", prompt_selection_ == 1u ? "yes" : "no");
        std::string payload = reply.dump();
        prompt_.send_failed = !transport_.send_text(payload);
    }

    void open_action_menu(const hg::App &app) {
        local_view_ = LocalView::ActionMenu;
        action_menu_online_ = app.online() && app.paired();
        selection_ = action_menu_online_ ? 6u : 4u;
    }

    void refresh_server_menu_labels() {
        server_menu_ptrs_.clear();
        active_server_slot_ = 0u;
        for (auto &entry : servers_) {
            bool active = active_server_slot_ == 0u && !active_server_url_.empty() &&
                          entry.url == active_server_url_;
            if (active) active_server_slot_ = entry.slot;
            entry.menu_label = format_server_menu_label(entry.name, active);
        }
        for (const auto &entry : servers_) server_menu_ptrs_.push_back(entry.menu_label.c_str());
        server_menu_ptrs_.push_back("BACK");
        if (local_view_ == LocalView::ServerSelect) {
            unsigned max_items = servers_.empty() ? 2u : static_cast<unsigned>(servers_.size() + 1u);
            if (selection_ >= max_items) selection_ = max_items - 1u;
        }
        t_embed_ui_invalidate_overlays();
    }

    void load_servers(hg::App &app, bool from_storage = false) {
        size_t previous_slot = active_server_slot_;
        for (auto &entry : servers_) wipe(entry.url);
        servers_.clear();
        bool server_read_failed = false;
        if (from_storage) {
            auto current = storage_.get("server");
            if (current) {
                active_server_url_ = std::move(*current);
            } else {
                server_read_failed = storage_.read_failed();
                active_server_url_.clear();
            }
            active_server_saved_ = true;
        }
        std::string active_name;
        uint8_t active_gen = 0;
        bool slot_read_failed = false;
        for (size_t slot = 1; slot <= HermesStorage::kMaxServers; ++slot) {
            std::string name, url;
            uint8_t gen = 0;
            if (!storage_.get_server_slot(slot, name, url, gen)) {
                if (storage_.read_failed()) slot_read_failed = true;
                continue;
            }
            ServerSlot entry;
            entry.slot = static_cast<unsigned>(slot);
            entry.identity_gen = gen;
            entry.name = std::move(name);
            entry.url = std::move(url);
            if (active_name.empty() && !active_server_url_.empty() &&
                entry.url == active_server_url_) {
                active_name = entry.name;
                active_gen = entry.identity_gen;
            }
            servers_.push_back(std::move(entry));
        }
        refresh_server_menu_labels();
        if (server_read_failed || (active_server_slot_ == 0u && slot_read_failed)) {
            // Transient read or parse failure on `server` or a server slot: preserve all stored
            // credentials untouched and fail closed with an ephemeral identity so an unreadable
            // slot cannot be mistaken for an unslotted gateway mismatch.
            if (from_storage) {
                app.set_identity_keys("", "");
            } else {
                active_server_saved_ = false;
                audio_.abort();
                clear_prompt_guard();
                app.set_server(active_server_url_, {}, "", "");
            }
        } else if (active_server_slot_ != 0u) {
            auto bind = HermesStorage::LegacyBind::Mismatch;
            bool migrated = true;
            if (active_server_saved_) {
                bind = storage_.bind_legacy_identity(active_server_url_);
                if (bind == HermesStorage::LegacyBind::Matches) {
                    migrated = storage_.migrate_legacy_identity(active_server_slot_, active_server_url_);
                }
            }
            if (bind == HermesStorage::LegacyBind::StorageError) {
                // Transient storage failure while checking legacy ownership: fail closed with
                // ephemeral identity so we never overwrite an empty slot and strand legacy pairing.
                app.set_identity_keys("", "");
            } else if (migrated) {
                char key_name[12], tok_name[12];
                HermesStorage::server_identity_keys(active_server_slot_, active_gen,
                                                    key_name, tok_name);
                app.set_identity_keys(key_name, tok_name);
            } else {
                // Legacy credentials belong to this exact gateway (leg_srv == active_server_url_)
                // but migration to the slot failed: keep using the bound legacy credentials
                // so pairing/token survive and migration retries next time.
                app.set_identity_keys("device_key", "token");
            }
        } else if (from_storage) {
            if (active_server_url_.empty()) {
                // No persisted server URL: preserve any stored legacy credentials untouched and
                // fail closed with an ephemeral identity so a compiled default_server_url cannot
                // receive another gateway's legacy credentials.
                app.set_identity_keys("", "");
            } else {
                auto bind = storage_.bind_legacy_identity(active_server_url_);
                if (bind == HermesStorage::LegacyBind::Mismatch) {
                    // Confirmed mismatch: active unslotted URL differs from the gateway that owns
                    // legacy credentials; erase them before begin(), or fall back to ephemeral.
                    if (storage_.erase_legacy_identity()) {
                        app.set_identity_keys("device_key", "token");
                    } else {
                        app.set_identity_keys("", "");
                    }
                } else if (bind == HermesStorage::LegacyBind::StorageError) {
                    // Transient storage failure: preserve existing credentials and fail closed.
                    app.set_identity_keys("", "");
                } else {
                    app.set_identity_keys("device_key", "token");
                }
            }
        } else if (previous_slot != 0u) {
            active_server_saved_ = false;
            wipe(active_server_url_);
            audio_.abort();
            clear_prompt_guard();
            app.set_server({}, {}, "", "");
        }
        app.set_server_label(active_name);
    }

    bool select_server_slot(hg::App &app, size_t index, bool close_menu = true) {
        if (index >= servers_.size()) return false;
        const ServerSlot &target = servers_[index];
        if (!active_server_url_.empty() && target.url == active_server_url_ &&
            active_server_slot_ == target.slot && !app.identity_ephemeral() &&
            app.online() && app.paired()) {
            app.set_server_label(target.name);
            bool url_ok = active_server_saved_ || storage_.persist_active_server(target.url);
            bool id_ok = app.persist_identity();
            active_server_saved_ = url_ok && id_ok;
            if (!active_server_saved_) {
                server_notice_ = "SETTING NOT SAVED";
                t_embed_ui_invalidate_overlays();
                return false;
            }
            server_notice_ = nullptr;
            if (close_menu) local_view_ = LocalView::None;
            return true;
        }
        bool saved_ok = storage_.persist_active_server(target.url);
        active_server_url_ = target.url;
        audio_.abort();
        clear_prompt_guard();
        auto bind = storage_.bind_legacy_identity(target.url);
        bool migrated = true;
        if (bind == HermesStorage::LegacyBind::Matches) {
            migrated = storage_.migrate_legacy_identity(target.slot, target.url);
        }
        if (bind == HermesStorage::LegacyBind::StorageError) {
            app.set_server(target.url, target.name, "", "");
            saved_ok = false;
        } else {
            char key_name[12], tok_name[12];
            if (migrated) {
                HermesStorage::server_identity_keys(target.slot, target.identity_gen,
                                                    key_name, tok_name);
            } else {
                std::snprintf(key_name, sizeof(key_name), "device_key");
                std::snprintf(tok_name, sizeof(tok_name), "token");
            }
            app.set_server(target.url, target.name, key_name, tok_name);
            saved_ok = saved_ok && app.persist_identity();
        }
        active_server_saved_ = saved_ok;
        refresh_server_menu_labels();
        if (saved_ok) {
            server_notice_ = nullptr;
            if (close_menu) local_view_ = LocalView::None;
        } else {
            server_notice_ = "SETTING NOT SAVED";
        }
        return saved_ok;
    }

    void load_voice_reply(hg::App &app) {
        auto value = storage_.get("voice_reply");
        esp_err_t error = storage_.last_error();
        bool valid = (error == ESP_OK || error == ESP_ERR_NVS_NOT_FOUND) &&
                     (!value || *value == "on" || *value == "off");
        app.set_voice_replies_enabled(valid && (!value || *value == "on"));
        if (!valid) {
            reply_audio_notice_ = "VOICE SETTING ERROR";
            local_view_ = LocalView::ReplyAudio;
            selection_ = 3u;
        }
    }

    // Reading text size: "normal", "large" or "xlarge" in NVS; anything else is normal.
    void load_text_size(hg::App &app) {
        auto value = storage_.get("text_size");
        int size = 1;
        if (value && *value == "large") size = 2;
        else if (value && *value == "xlarge") size = 3;
        app.set_text_size(size);
    }

    void handle_menu_input(hg::App &app, const t_embed_input_event_t &input) {
        if (local_view_ == LocalView::ReplyAudio) {
            selection_ = t_embed_menu_move(selection_, input.detents, 4u);
            if (input.short_click && input.press_context == T_EMBED_INPUT_HERMES_MENU) {
                if (selection_ == 0u) {
                    app.set_voice_replies_enabled(!app.voice_replies_enabled());
                    storage_.set("voice_reply", app.voice_replies_enabled() ? "on" : "off");
                    if (storage_.last_error() == ESP_OK) {
                        reply_audio_notice_ = nullptr;
                        local_view_ = LocalView::None;
                    } else {
                        reply_audio_notice_ = "SETTING NOT SAVED";
                    }
                    t_embed_ui_invalidate_overlays();
                } else if (selection_ == 1u) {
                    volume_draft_ = read_volume();
                    std::snprintf(volume_label_, sizeof(volume_label_), "VOLUME %u PCT", volume_draft_);
                    local_view_ = LocalView::Volume;
                } else if (selection_ == 2u) {
                    int next = app.text_size() % 3 + 1;
                    app.set_text_size(next);
                    storage_.set("text_size", next == 3 ? "xlarge" : next == 2 ? "large" : "normal");
                    reply_audio_notice_ = storage_.last_error() == ESP_OK ? nullptr : "SETTING NOT SAVED";
                    t_embed_ui_invalidate_overlays();
                } else {
                    open_action_menu(app);
                }
            }
            return;
        }
        if (local_view_ == LocalView::ServerSelect) {
            unsigned item_count = servers_.empty() ? 2u : static_cast<unsigned>(servers_.size() + 1u);
            selection_ = t_embed_menu_move(selection_, input.detents, item_count);
            if (input.short_click && input.press_context == T_EMBED_INPUT_HERMES_MENU) {
                if (selection_ + 1u == item_count) {
                    server_notice_ = nullptr;
                    open_action_menu(app);
                } else if (!servers_.empty()) {
                    (void)select_server_slot(app, selection_, true);
                }
            }
            return;
        }
        if (local_view_ == LocalView::WifiNetwork) {
            selection_ = t_embed_menu_move(selection_, input.detents, 4u);
            if (input.short_click && input.press_context == T_EMBED_INPUT_HERMES_MENU) {
                if (selection_ == 3u) {
                    open_action_menu(app);
                } else if (wifi_ && wifi_->choose_network(selection_ == 2u ? 1u : 0u,
                                                         selection_ == 0u, system_.now_ms())) {
                    wifi_up_ = false;
                    audio_.abort();
                    app.on_network(false, selection_ == 2u ? "Connecting to phone hotspot" : "Connecting to home Wi-Fi");
                    local_view_ = LocalView::None;
                }
            }
            return;
        }
        if (local_view_ == LocalView::Volume) {
            int64_t next = static_cast<int64_t>(volume_draft_) +
                           static_cast<int64_t>(input.detents) * 5;
            unsigned previous = volume_draft_;
            volume_draft_ = static_cast<unsigned>(std::max<int64_t>(0,
                std::min<int64_t>(100, next)));
            std::snprintf(volume_label_, sizeof(volume_label_), "VOLUME %u PCT", volume_draft_);
            // The overlay cache keys on pointers; volume_label_ is rewritten in
            // place, so force a redraw when its text changes.
            if (volume_draft_ != previous) t_embed_ui_invalidate_overlays();
            if (input.short_click && input.press_context == T_EMBED_INPUT_HERMES_MENU) {
                char command[32];
                std::snprintf(command, sizeof(command), "set volume %u", volume_draft_);
                (void)app.console(command);
                local_view_ = LocalView::ReplyAudio;
                selection_ = 3u;
            }
            return;
        }

        if (local_view_ == LocalView::NewSessionConfirm) {
            selection_ = t_embed_menu_move(selection_, input.detents, 2u);
            if (input.short_click && input.press_context == T_EMBED_INPUT_HERMES_MENU) {
                if (selection_ == 0u && !prompt_.active) {
                    audio_.abort();
                    (void)app.console("new-session");
                    local_view_ = LocalView::None;
                } else {
                    open_action_menu(app);
                }
            }
            return;
        }

        size_t count = app.online() && app.paired() ? 7u : 5u;
        if (input.detents != 0) selection_ = t_embed_menu_move(selection_, input.detents,
                                                                 static_cast<unsigned>(count));
        if (!input.short_click || input.press_context != T_EMBED_INPUT_HERMES_MENU) return;

        if (count == 5u) {
            switch (selection_) {
                case 0:
                    local_view_ = LocalView::ServerSelect;
                    server_notice_ = nullptr;
                    selection_ = servers_.empty() ? 1u : static_cast<unsigned>(servers_.size());
                    break;
                case 1:
                    local_view_ = LocalView::WifiNetwork;
                    selection_ = 3u;
                    break;
                case 2:
                    local_view_ = LocalView::ReplyAudio;
                    selection_ = 0u;
                    break;
                case 3:
                    restart_to_launcher(app);
                    break;
                default:
                    local_view_ = LocalView::None;
                    break;
            }
            return;
        }

        switch (selection_) {
            case 0:
                if (!prompt_.active) {
                    audio_.abort();
                    app.on_button(hg::Button::Cancel, true);
                    app.on_button(hg::Button::Cancel, false);
                }
                local_view_ = LocalView::None;
                break;
            case 1:
                local_view_ = LocalView::NewSessionConfirm;
                selection_ = 1u;  // No is the safe default.
                break;
            case 2:
                local_view_ = LocalView::ServerSelect;
                server_notice_ = nullptr;
                selection_ = servers_.empty() ? 1u : static_cast<unsigned>(servers_.size());
                break;
            case 3:
                local_view_ = LocalView::ReplyAudio;
                selection_ = 0u;
                break;
            case 4:
                local_view_ = LocalView::WifiNetwork;
                selection_ = 3u;
                break;
            case 5:
                restart_to_launcher(app);
                break;
            default:
                local_view_ = LocalView::None;
                break;
        }
    }

    unsigned read_volume() {
        auto value = storage_.get("volume");
        if (!value) return 70;
        char *end = nullptr;
        long parsed = std::strtol(value->c_str(), &end, 10);
        if (end == value->c_str() || *end != '\0') return 70;
        return static_cast<unsigned>(std::max<long>(0, std::min<long>(100, parsed)));
    }

    void send_scroll(hg::App &app, int detents) {
        int count = std::min(32, std::abs(detents));
        hg::Button button = detents > 0 ? hg::Button::Down : hg::Button::Up;
        for (int i = 0; i < count; i++) app.on_button(button, true);
    }

    void render_local_view(const hg::App &app) {
        bool visible = local_view_ != LocalView::None;
        if (visible && !display_suppressed_) {
            t_embed_ui_set_frame_flush_suppressed(true);
            display_suppressed_ = true;
        }
        if (local_view_ == LocalView::Prompt) {
            unsigned outcome = prompt_.expired ? 2u : prompt_.answered
                ? (prompt_.send_failed ? 3u : 1u) : prompt_arming_notice_ ? 4u : 0u;
            t_embed_ui_render_prompt_overlay(app.model().headline.c_str(),
                app.model().detail.c_str(), prompt_scroll_, answer_view_,
                prompt_selection_, outcome);
        } else if (local_view_ == LocalView::ActionMenu) {
            static const char *const active_items[] = {
                "CANCEL TURN", "NEW CONVERSATION", "HERMES AGENT", "REPLY SETTINGS",
                "WI-FI NETWORK", "HOME", "BACK"};
            static const char *const offline_items[] = {
                "HERMES AGENT", "WI-FI NETWORK", "REPLY SETTINGS", "HOME", "BACK"};
            if (app.online() && app.paired()) {
                t_embed_ui_render_menu_overlay("HERMES MENU", active_items, 7u,
                    selection_, "TURN SELECT PRESS OPEN");
            } else {
                t_embed_ui_render_menu_overlay("HERMES", offline_items, 5u,
                    selection_ % 5u, "TURN SELECT PRESS OPEN");
            }
        } else if (local_view_ == LocalView::ServerSelect) {
            if (servers_.empty()) {
                static const char *const empty_items[] = {"USE USB: SERVER 1-8", "BACK"};
                t_embed_ui_render_menu_overlay("HERMES AGENT", empty_items, 2u,
                    selection_, server_notice_ ? server_notice_ : "CONFIGURE OVER USB");
            } else {
                t_embed_ui_render_menu_overlay("HERMES AGENT", server_menu_ptrs_.data(),
                    static_cast<unsigned>(server_menu_ptrs_.size()), selection_,
                    server_notice_ ? server_notice_ : "TURN SELECT PRESS SWITCH");
            }
        } else if (local_view_ == LocalView::ReplyAudio) {
            static const char *const items[2][3][4] = {
                {{"VOICE REPLIES: OFF", "VOLUME", "TEXT SIZE: NORMAL", "BACK"},
                 {"VOICE REPLIES: OFF", "VOLUME", "TEXT SIZE: LARGE", "BACK"},
                 {"VOICE REPLIES: OFF", "VOLUME", "TEXT SIZE: X-LARGE", "BACK"}},
                {{"VOICE REPLIES: ON", "VOLUME", "TEXT SIZE: NORMAL", "BACK"},
                 {"VOICE REPLIES: ON", "VOLUME", "TEXT SIZE: LARGE", "BACK"},
                 {"VOICE REPLIES: ON", "VOLUME", "TEXT SIZE: X-LARGE", "BACK"}}};
            t_embed_ui_render_menu_overlay("REPLY SETTINGS",
                items[app.voice_replies_enabled() ? 1 : 0][app.text_size() - 1], 4u, selection_,
                reply_audio_notice_ ? reply_audio_notice_ : "TURN SELECT PRESS CHANGE");
        } else if (local_view_ == LocalView::WifiNetwork) {
            const char *const items[] = {"AUTO (HOME FIRST)", "HOME WI-FI",
                wifi_ && wifi_->fallback_configured() ? "PHONE HOTSPOT" : "HOTSPOT NOT SET", "BACK"};
            const char *mode = wifi_ && !wifi_->automatic()
                ? (wifi_->using_fallback() ? "MODE PHONE HOTSPOT" : "MODE HOME WI-FI") : "MODE AUTO";
            t_embed_ui_render_menu_overlay("WI-FI NETWORK", items, 4u, selection_, mode);
        } else if (local_view_ == LocalView::NewSessionConfirm) {
            static const char *const items[] = {"YES", "NO"};
            t_embed_ui_render_menu_overlay("START NEW CONVERSATION?", items, 2u,
                selection_, "TURN SELECT PRESS CONFIRM");
        } else if (local_view_ == LocalView::Volume) {
            const char *const items[] = {volume_label_};
            t_embed_ui_render_menu_overlay("SPEAKER VOLUME", items, 1u, 0u,
                "TURN ADJUST PRESS SAVE");
        } else if (display_suppressed_) {
            display_suppressed_ = false;
            t_embed_ui_set_frame_flush_suppressed(false);
            t_embed_ui_invalidate_overlays();
            if (display_.ready()) t_embed_ui_flush_framebuffer(display_.framebuffer(), 0, 170);
        }
    }

    void pump_microphone(hg::App &app) {
        if (app.screen() != hg::Screen::Listening || audio_.microphone_status() != ESP_OK) {
            mic_capture_active_ = false;
            return;
        }
        if (!mic_capture_active_) {
            audio_.activate_microphone_capture();
            mic_capture_active_ = true;
        }
        int16_t samples[320];
        size_t count = audio_.read_microphone(samples, sizeof(samples) / sizeof(samples[0]));
        if (count) app.on_mic_samples(samples, count);
    }

    void poll_network(hg::App &app) {
        if (!net_events_) return;
        NetworkEvent event{};
        while (xQueueReceive(net_events_, &event, 0) == pdTRUE) {
            wifi_disconnect_reason_ = event.reason;
            wifi_disconnect_rssi_ = event.rssi;
            if (event.up) {
                wifi_up_ = true;
                wifi_->connected();
                app.on_network(true, event.detail);
            } else {
                wifi_up_ = false;
                audio_.abort();
                app.on_network(false, event.detail);
                wifi_->disconnected(system_.now_ms());
            }
        }
        if (!wifi_up_ && wifi_->connect_retry_due(system_.now_ms()))
            wifi_->retry(system_.now_ms());
    }

    static bool parse_wifi(std::string_view line, std::string &ssid,
                           std::string &password) {
        size_t cursor = line.find(' ');
        if (!parse_quoted(line, cursor, 32, ssid) || ssid.empty() ||
            !parse_quoted(line, cursor, 63, password) || cursor != line.size())
            return false;
        return true;
    }

    static bool parse_server(std::string_view line, std::string &url) {
        size_t cursor = 6;
        return parse_quoted(line, cursor, 255, url) && cursor == line.size() &&
               valid_server_url(url);
    }

    static bool parse_server_slot_set(std::string_view line, size_t &slot,
                                      std::string &name, std::string &url) {
        size_t cursor = 6;
        while (cursor < line.size() && (line[cursor] == ' ' || line[cursor] == '\t')) cursor++;
        if (cursor >= line.size() || line[cursor] < '1' || line[cursor] > '8') return false;
        slot = static_cast<size_t>(line[cursor++] - '0');
        if (cursor >= line.size() || (line[cursor] != ' ' && line[cursor] != '\t')) return false;
        return parse_quoted(line, cursor, HermesStorage::kMaxServerNameBytes, name) &&
               valid_server_name(name) &&
               parse_quoted(line, cursor, 255, url) && cursor == line.size() &&
               valid_server_url(url);
    }

    static bool parse_server_slot_index(std::string_view line, size_t prefix_len, size_t &slot) {
        size_t cursor = prefix_len;
        while (cursor < line.size() && (line[cursor] == ' ' || line[cursor] == '\t')) cursor++;
        if (cursor >= line.size() || line[cursor] < '1' || line[cursor] > '8') return false;
        slot = static_cast<size_t>(line[cursor++] - '0');
        while (cursor < line.size() && (line[cursor] == ' ' || line[cursor] == '\t')) cursor++;
        return cursor == line.size();
    }

    bool init_usb() {
        if (usb_serial_jtag_is_driver_installed()) return true;
        usb_serial_jtag_driver_config_t config = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
        config.tx_buffer_size = 2048;
        config.rx_buffer_size = 1024;
        return usb_serial_jtag_driver_install(&config) == ESP_OK;
    }

    void write_usb(std::string_view line) {
        if (!usb_ready_) return;
        std::string output(line);
        output.push_back('\n');
        (void)usb_serial_jtag_write_bytes(output.data(), output.size(), pdMS_TO_TICKS(20));
    }

    void poll_usb(hg::App &app, bool &restart_requested) {
        uint8_t input[64];
        int count = usb_serial_jtag_read_bytes(input, sizeof(input), 0);
        for (int i = 0; i < count; i++) {
            char value = static_cast<char>(input[i]);
            if (value == '\r') continue;
            if (value == '\n') {
                if (usb_discard_line_) {
                    write_usb("ERR LINE TOO LONG");
                } else if (usb_line_size_ != 0) {
                    usb_line_[usb_line_size_] = '\0';
                    restart_requested = process_usb_line(app,
                        std::string_view(usb_line_, usb_line_size_));
                }
                secure_zero(usb_line_, sizeof(usb_line_));
                usb_line_size_ = 0;
                usb_discard_line_ = false;
                if (restart_requested) break;
            } else if (!usb_discard_line_) {
                if (usb_line_size_ + 1 < sizeof(usb_line_)) {
                    usb_line_[usb_line_size_++] = value;
                } else {
                    secure_zero(usb_line_, sizeof(usb_line_));
                    usb_line_size_ = 0;
                    usb_discard_line_ = true;
                }
            }
        }
        secure_zero(input, sizeof(input));
    }

    bool process_usb_line(hg::App &app, std::string_view line) {
        if (line == "HELP") {
            write_usb("Commands: WIFI \"ssid\" \"password\" | WIFI2 \"ssid\" \"password\" | SERVER \"ws[s]://host/path\" | SERVER <1-8> \"name\" \"ws[s]://host/path\" | SERVERUSE <1-8> | SERVERDEL <1-8> | SERVERS | STATUS | DIAG");
        } else if (line == "SERVERS") {
            std::string out = "OK SERVERS COUNT=" + std::to_string(servers_.size()) +
                              " ACTIVE=" + std::to_string(active_server_slot_);
            if (!servers_.empty()) {
                out += " SLOTS=";
                for (size_t i = 0; i < servers_.size(); ++i) {
                    if (i != 0) out.push_back(',');
                    out += std::to_string(servers_[i].slot);
                    out.push_back(':');
                    out += servers_[i].name;
                }
            }
            write_usb(out);
        } else if (line == "STATUS") {
            bool wifi_configured = configured("wifi_ssid");
            bool fallback_configured = configured("wifi2_ssid");
            bool server_configured = configured("server");
            char result[300];
            std::snprintf(result, sizeof(result),
                "OK STATUS WIFI_CONFIGURED=%s WIFI2_CONFIGURED=%s WIFI_PROFILE=%s WIFI_MODE=%s SERVER_CONFIGURED=%s SERVERS=%u ACTIVE_SERVER=%u WIFI=%s HERMES=%s PAIRED=%s MIC=%s SPEAKER=%s NVS=%s",
                wifi_configured ? "YES" : "NO", fallback_configured ? "YES" : "NO",
                wifi_ && wifi_->using_fallback() ? "FALLBACK" : "PRIMARY",
                wifi_ && !wifi_->automatic() ? "MANUAL" : "AUTO",
                server_configured ? "YES" : "NO",
                static_cast<unsigned>(servers_.size()), active_server_slot_,
                wifi_up_ ? "UP" : "DOWN", hg::screen_name(app.screen()),
                app.paired() ? "YES" : "NO",
                audio_.microphone_status() == ESP_OK ? "READY" : "ERROR",
                audio_.speaker_status() == ESP_OK ? "READY" : "ERROR",
                nvs_ready_ ? "READY" : "ERROR");
            write_usb(result);
        } else if (line == "DIAG") {
            char result[320];
            std::snprintf(result, sizeof(result),
                "OK DIAG INTERNAL_FREE=%u INTERNAL_LARGEST=%u PSRAM_FREE=%u NVS_ERROR=%s WIFI_ERROR=%s WIFI_REASON=%u WIFI_RSSI=%d MIC_ERROR=%s SPEAKER_ERROR=%s",
                static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
                static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                esp_err_to_name(storage_.last_error()),
                esp_err_to_name(wifi_ ? wifi_->last_error() : ESP_ERR_INVALID_STATE),
                static_cast<unsigned>(wifi_disconnect_reason_),
                static_cast<int>(wifi_disconnect_rssi_),
                esp_err_to_name(audio_.microphone_status()),
                esp_err_to_name(audio_.speaker_status()));
            write_usb(result);
        } else if (has_prefix(line, "WIFI ") || has_prefix(line, "WIFI2 ")) {
            bool fallback = has_prefix(line, "WIFI2 ");
            std::string ssid, password;
            bool valid = parse_wifi(line, ssid, password);
            if (!valid) {
                wipe(ssid);
                wipe(password);
                write_usb(fallback ? "ERR WIFI2 SYNTAX; USE QUOTED VALUES" : "ERR WIFI SYNTAX; USE QUOTED VALUES");
                return false;
            }
            if (!nvs_ready_) {
                wipe(ssid);
                wipe(password);
                write_usb("ERR NVS UNAVAILABLE; SETTINGS WERE NOT ERASED");
                return false;
            }
            bool saved = storage_.set_wifi(ssid, password, fallback);
            wipe(ssid);
            wipe(password);
            if (!saved) {
                write_usb(fallback ? "ERR WIFI2 SAVE FAILED" : "ERR WIFI SAVE FAILED");
                return false;
            }
            write_usb(fallback ? "OK WIFI2 SAVED; RESTARTING" : "OK WIFI SAVED; RESTARTING");
            return true;
        } else if (has_prefix(line, "SERVERUSE ")) {
            size_t slot = 0;
            if (!parse_server_slot_index(line, 9, slot)) {
                write_usb("ERR SERVERUSE SYNTAX; USE SERVERUSE <1-8>");
                return false;
            }
            if (!nvs_ready_) {
                write_usb("ERR NVS UNAVAILABLE; SETTINGS WERE NOT ERASED");
                return false;
            }
            size_t index = servers_.size();
            for (size_t i = 0; i < servers_.size(); ++i) {
                if (servers_[i].slot == slot) { index = i; break; }
            }
            if (index == servers_.size()) {
                write_usb("ERR SERVER SLOT EMPTY");
                return false;
            }
            bool saved = select_server_slot(app, index, false);
            if (!saved) {
                write_usb("ERR SERVER SAVE FAILED");
                return false;
            }
            char reply[40];
            std::snprintf(reply, sizeof(reply), "OK SERVER %u SELECTED", static_cast<unsigned>(slot));
            write_usb(reply);
            return false;
        } else if (has_prefix(line, "SERVERDEL ")) {
            size_t slot = 0;
            if (!parse_server_slot_index(line, 9, slot)) {
                write_usb("ERR SERVERDEL SYNTAX; USE SERVERDEL <1-8>");
                return false;
            }
            if (!nvs_ready_) {
                write_usb("ERR NVS UNAVAILABLE; SETTINGS WERE NOT ERASED");
                return false;
            }
            std::string old_name, old_url;
            bool had_old = storage_.get_server_slot(slot, old_name, old_url);
            if (!had_old && storage_.read_failed()) {
                for (const auto &entry : servers_) {
                    if (entry.slot == slot) {
                        old_url = entry.url;
                        had_old = true;
                        break;
                    }
                }
                if (!had_old) {
                    wipe(old_url);
                    write_usb("ERR SERVER DELETE FAILED");
                    return false;
                }
            }
            // Clear any matching persisted `server` and bound legacy credentials BEFORE removing
            // the slot record so a failure leaves the slot intact and retryable via SERVERDEL.
            if (had_old &&
                (!storage_.clear_persisted_server_if(old_url) ||
                 !storage_.erase_legacy_identity_if_owner(old_url))) {
                if (active_server_url_ == old_url) active_server_saved_ = false;
                wipe(old_url);
                write_usb("ERR SERVER DELETE FAILED");
                return false;
            }
            if (had_old && active_server_url_ == old_url) active_server_saved_ = false;
            if (!storage_.erase_server_slot(slot)) {
                wipe(old_url);
                write_usb("ERR SERVER DELETE FAILED");
                return false;
            }
            if (had_old && active_server_url_ == old_url) wipe(active_server_url_);
            wipe(old_url);
            load_servers(app);
            char reply[40];
            std::snprintf(reply, sizeof(reply), "OK SERVER %u DELETED", static_cast<unsigned>(slot));
            write_usb(reply);
            return false;
        } else if (has_prefix(line, "SERVER ")) {
            size_t first = 6;
            while (first < line.size() && (line[first] == ' ' || line[first] == '\t')) first++;
            if (first < line.size() && line[first] != '"') {
                size_t slot = 0;
                std::string name, url;
                if (!parse_server_slot_set(line, slot, name, url)) {
                    wipe(url);
                    write_usb("ERR SERVER SLOT SYNTAX; USE SERVER <1-8> \"name\" \"ws[s]://host/path\"");
                    return false;
                }
                if (!nvs_ready_) {
                    wipe(url);
                    write_usb("ERR NVS UNAVAILABLE; SETTINGS WERE NOT ERASED");
                    return false;
                }
                for (const auto &entry : servers_) {
                    if (entry.slot != slot && entry.url == url) {
                        wipe(url);
                        write_usb("ERR SERVER URL ALREADY IN ANOTHER SLOT");
                        return false;
                    }
                }
                std::string old_name, old_url;
                bool had_old = storage_.get_server_slot(slot, old_name, old_url);
                if (!had_old && storage_.read_failed()) {
                    wipe(old_url);
                    wipe(url);
                    write_usb("ERR SERVER SAVE FAILED");
                    return false;
                }
                if (auto persisted = storage_.get("server"); persisted && !persisted->empty()) {
                    (void)storage_.ensure_legacy_bound(*persisted);
                    wipe(*persisted);
                }
                bool url_replacing = had_old && old_url != url;
                // Clear any matching persisted `server` and bound legacy credentials BEFORE
                // overwriting the slot record so a failure leaves the old slot intact and retryable.
                if (url_replacing &&
                    (!storage_.clear_persisted_server_if(old_url) ||
                     !storage_.erase_legacy_identity_if_owner(old_url))) {
                    if (active_server_url_ == old_url) active_server_saved_ = false;
                    wipe(old_url);
                    wipe(url);
                    write_usb("ERR SERVER SAVE FAILED");
                    return false;
                }
                if (url_replacing && active_server_url_ == old_url) active_server_saved_ = false;
                bool saved = storage_.set_server_slot(slot, name, url);
                if (saved && url_replacing && active_server_url_ == old_url)
                    wipe(active_server_url_);
                wipe(old_url);
                wipe(url);
                if (!saved) {
                    write_usb("ERR SERVER SAVE FAILED");
                    return false;
                }
                load_servers(app);
                char reply[40];
                std::snprintf(reply, sizeof(reply), "OK SERVER %u SAVED", static_cast<unsigned>(slot));
                write_usb(reply);
                return false;
            }
            std::string url;
            if (!parse_server(line, url)) {
                wipe(url);
                write_usb("ERR SERVER SYNTAX; USE A QUOTED WS OR WSS URL");
                return false;
            }
            if (!nvs_ready_) {
                wipe(url);
                write_usb("ERR NVS UNAVAILABLE; SETTINGS WERE NOT ERASED");
                return false;
            }
            bool saved = storage_.save_single_server(url);
            wipe(url);
            if (!saved) {
                write_usb("ERR SERVER SAVE FAILED");
                return false;
            }
            write_usb("OK SERVER SAVED; RESTARTING");
            return true;
        } else if (!line.empty()) {
            write_usb("ERR UNKNOWN COMMAND; SEND HELP");
        }
        return false;
    }

    bool configured(std::string_view key) {
        auto value = storage_.get(key);
        bool result = value && !value->empty();
        if (value && (key == "wifi_pass" || key == "wifi2_pass" || key == "server")) wipe(*value);
        return result;
    }

    void restart_to_launcher(hg::App &app) {
        if (app.screen() != hg::Screen::Prompt && !prompt_.active) {
            if (app.screen() == hg::Screen::Listening) {
                app.on_button(hg::Button::Cancel, true);
                app.on_button(hg::Button::Cancel, false);
            } else if (app.screen() == hg::Screen::Thinking ||
                       app.screen() == hg::Screen::Responding) {
                app.on_button(hg::Button::Cancel, true);
                app.on_button(hg::Button::Cancel, false);
            }
        }
        audio_.stop();
        audio_.abort();
        while (gpio_get_level(GPIO_NUM_0) == 0) vTaskDelay(pdMS_TO_TICKS(5));
        if (usb_ready_) (void)usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(100));
        esp_restart();
    }

    void return_to_launcher_overlay(const char *message) {
        static const char *const items[] = {"RESTART DEVICE"};
        t_embed_ui_set_frame_flush_suppressed(false);
        t_embed_ui_render_menu_overlay("HERMES ERROR", items, 1u, 0u, message);
    }

    void process_launcher_error() {
        for (;;) {
            t_embed_input_event_t input{};
            t_embed_ui_poll_input(T_EMBED_INPUT_HERMES_OFFLINE, 800u, &input);
            if (input.short_click) esp_restart();
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }

    HermesSystem system_;
    HermesStorage storage_;
    HermesDisplay display_;
    TEmbedHermesAudio audio_;
    t_embed::HermesTransport transport_;
    std::unique_ptr<HermesWifi> wifi_;
    QueueHandle_t net_events_ = nullptr;
    PromptGuard prompt_;
    LocalView local_view_ = LocalView::None;
    const char *reply_audio_notice_ = nullptr;
    const char *server_notice_ = nullptr;
    std::vector<ServerSlot> servers_;
    std::vector<const char *> server_menu_ptrs_;
    std::string active_server_url_;
    unsigned active_server_slot_ = 0;
    bool active_server_saved_ = true;
    std::string view_prompt_id_;
    unsigned prompt_scroll_ = 0;
    unsigned prompt_selection_ = 0;
    unsigned selection_ = 0;
    unsigned volume_draft_ = 70;
    char volume_label_[24] = "VOLUME 70 PCT";
    char usb_line_[kUsbLineBytes]{};
    size_t usb_line_size_ = 0;
    bool usb_discard_line_ = false;
    bool answer_view_ = false;
    bool action_menu_online_ = false;
    bool prompt_arming_notice_ = false;
    bool display_suppressed_ = false;
    bool mic_capture_active_ = false;
    bool ptt_active_ = false;
    bool wifi_up_ = false;
    uint16_t wifi_disconnect_reason_ = 0;
    int8_t wifi_disconnect_rssi_ = 0;
    bool nvs_ready_ = false;
    bool usb_ready_ = false;
    bool transport_ready_ = false;
};

}  // namespace

extern "C" void t_embed_hermes_run(void) {
    HermesRunner runner;
    runner.run();
}
