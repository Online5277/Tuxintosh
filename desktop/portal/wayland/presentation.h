// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "presentation-time.h"
#include <QtCore/QPointer>
#include <QtWaylandCompositor/QWaylandOutput>
#include <QtWaylandCompositor/QWaylandSurface>
#include <QtWaylandCompositor/private/qwaylandoutput_p.h>
#include <algorithm>
#include <cstdint>
#include <time.h>
#include <vector>

// Standards-compliant wp_presentation (presentation-time v2) implementation.
// Delivers monotonic CLOCK_MONOTONIC timestamps and exact refresh intervals so
// Chromium/Electron (ozone/wayland), Firefox, GTK4, Qt6 and SDL clients lock
// their BeginFrame/VSync cadence to the host display's native refresh rate
// instead of falling back to 60 Hz.
class Presentation {
    struct Entry {
        Presentation* owner = nullptr;
        wl_resource* resource = nullptr;
        wl_resource* surfaceRes = nullptr;
        QPointer<QWaylandSurface> surface;
        timespec commitTs{};
        bool committed = false;
    };
    wl_global* global = nullptr;
    QWaylandOutput* output = nullptr;
    uint32_t refreshNs = 16666667u;
    uint64_t msc = 0;
    std::vector<Entry*> entries;

    static void destroyReq(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

    static void onFeedbackDestroy(wl_resource* r) {
        auto* e = static_cast<Entry*>(wl_resource_get_user_data(r));
        if (!e) return;
        wl_resource_set_user_data(r, nullptr);
        if (e->owner) {
            auto& v = e->owner->entries;
            v.erase(std::remove(v.begin(), v.end(), e), v.end());
        }
        delete e;
    }

    static void feedbackReq(wl_client* client, wl_resource* res, wl_resource* surfaceRes, uint32_t id) {
        auto* self = static_cast<Presentation*>(wl_resource_get_user_data(res));
        const uint32_t ver = wl_resource_get_version(res);
        wl_resource* fb = wl_resource_create(client, &wp_presentation_feedback_interface, ver, id);
        if (!fb) {
            wl_client_post_no_memory(client);
            return;
        }
        auto* surface = QWaylandSurface::fromResource(surfaceRes);
        if (!surface) {
            wl_resource_set_implementation(fb, nullptr, nullptr, nullptr);
            wp_presentation_feedback_send_discarded(fb);
            wl_resource_destroy(fb);
            return;
        }
        auto* entry = new Entry{self, fb, surfaceRes, surface, {}, false};
        wl_resource_set_implementation(fb, nullptr, entry, onFeedbackDestroy);
        self->entries.push_back(entry);
    }

    static void bind(wl_client* client, void* data, uint32_t version, uint32_t id) {
        static const struct wp_presentation_interface iface{destroyReq, feedbackReq};
        const uint32_t bound = std::min(version, 2u);
        wl_resource* r = wl_resource_create(client, &wp_presentation_interface, bound, id);
        if (!r) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(r, &iface, data, nullptr);
        wp_presentation_send_clock_id(r, static_cast<uint32_t>(CLOCK_MONOTONIC));
    }

    void finishDiscarded(Entry* e) {
        wl_resource* fb = e->resource;
        if (!fb) return;
        wp_presentation_feedback_send_discarded(fb);
        wl_resource_destroy(fb);
    }

public:
    void setup(wl_display* display, QWaylandOutput* out, uint32_t periodNs) {
        output = out;
        refreshNs = periodNs ? periodNs : 16666667u;
        global = wl_global_create(display, &wp_presentation_interface, 2, this, bind);
    }

    void setRefresh(uint32_t periodNs) {
        refreshNs = periodNs ? periodNs : 16666667u;
    }

    void commit(wl_resource* surfaceRes) {
        if (entries.empty()) return;
        timespec now{};
        clock_gettime(CLOCK_MONOTONIC, &now);
        std::vector<Entry*> superseded;
        for (Entry* e : entries) {
            if (e->surfaceRes != surfaceRes) continue;
            if (e->committed) superseded.push_back(e);
            else {
                e->commitTs = now;
                e->committed = true;
            }
        }
        for (Entry* e : superseded) finishDiscarded(e);
    }

    void discardSurface(QWaylandSurface* surface) {
        if (!surface || entries.empty()) return;
        std::vector<Entry*> dead;
        for (Entry* e : entries) {
            if (e->surface == surface) dead.push_back(e);
        }
        for (Entry* e : dead) finishDiscarded(e);
    }

    void present() {
        ++msc;
        if (entries.empty()) return;
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const uint32_t mscHi = static_cast<uint32_t>(msc >> 32);
        const uint32_t mscLo = static_cast<uint32_t>(msc & 0xffffffffu);
        constexpr uint32_t flags = WP_PRESENTATION_FEEDBACK_KIND_VSYNC |
                                   WP_PRESENTATION_FEEDBACK_KIND_HW_CLOCK |
                                   WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY;
        std::vector<Entry*> ready;
        std::vector<Entry*> dead;
        for (Entry* e : entries) {
            if (!e->surface) dead.push_back(e);
            else if (e->committed) ready.push_back(e);
        }
        for (Entry* e : dead) finishDiscarded(e);
        for (Entry* e : ready) {
            wl_resource* fb = e->resource;
            if (!fb) continue;
            // Ensure presented timestamp is strictly after commit time so Chromium
            // Viz never computes negative frame latency when a commit lands right
            // beside the monotonic vblank tick.
            timespec pts = ts;
            if (pts.tv_sec < e->commitTs.tv_sec ||
                (pts.tv_sec == e->commitTs.tv_sec && pts.tv_nsec <= e->commitTs.tv_nsec)) {
                pts = e->commitTs;
                pts.tv_nsec += 1000;
                if (pts.tv_nsec >= 1000000000L) {
                    pts.tv_sec += 1;
                    pts.tv_nsec -= 1000000000L;
                }
            }
            const uint64_t psec = static_cast<uint64_t>(pts.tv_sec);
            wl_client* client = wl_resource_get_client(fb);
            if (output && client) {
                const auto resources = QWaylandOutputPrivate::get(output)->resourceMap();
                const auto range = resources.equal_range(client);
                for (auto it = range.first; it != range.second; ++it) {
                    wp_presentation_feedback_send_sync_output(fb, it.value()->handle);
                }
            }
            wp_presentation_feedback_send_presented(
                fb,
                static_cast<uint32_t>(psec >> 32),
                static_cast<uint32_t>(psec & 0xffffffffu),
                static_cast<uint32_t>(pts.tv_nsec),
                refreshNs, mscHi, mscLo, flags);
            wl_resource_destroy(fb);
        }
    }

    ~Presentation() {
        while (!entries.empty()) {
            Entry* e = entries.back();
            entries.pop_back();
            e->owner = nullptr;
            if (e->resource) wl_resource_set_user_data(e->resource, nullptr);
            delete e;
        }
        if (global) wl_global_destroy(global);
    }
};
