#include "wifipolicy.h"

wp_action_t wp_start(wp_t *w, int sta_configured, int ap_allowed, uint32_t now_ms) {
    w->sta_configured = sta_configured;
    w->ap_allowed = ap_allowed || !sta_configured;
    w->since_ms = now_ms;
    if (sta_configured) { w->state = WP_TRY_STA; return WP_STA_ONLY; }
    w->state = WP_AP;
    return WP_AP_ONLY;
}

static uint32_t elapsed(const wp_t *w, uint32_t now_ms) { return (uint32_t)(now_ms - w->since_ms); }

wp_action_t wp_step(wp_t *w, uint32_t now_ms, int sta_connected, int ap_clients) {
    switch (w->state) {
    case WP_TRY_STA:
        if (sta_connected) { w->state = WP_STA_UP; w->since_ms = now_ms; return WP_NONE; }
        if (elapsed(w, now_ms) >= WP_TRY_MS) {
            w->since_ms = now_ms;
            if (!w->ap_allowed) return WP_STA_ONLY;            /* stay a station and try again */
            w->state = WP_AP;
            return WP_AP_ONLY;
        }
        return WP_NONE;
    case WP_STA_UP:
        if (sta_connected) { w->since_ms = now_ms; return WP_NONE; }   /* since_ms = the last time it was seen up */
        if (elapsed(w, now_ms) >= WP_LOST_MS) {
            w->since_ms = now_ms;
            if (!w->ap_allowed) { w->state = WP_TRY_STA; return WP_STA_ONLY; }
            w->state = WP_AP;
            return WP_AP_ONLY;
        }
        return WP_NONE;
    case WP_AP:
        if (w->sta_configured && ap_clients == 0 && elapsed(w, now_ms) >= WP_RETRY_MS) {
            w->state = WP_AP_RETRY;
            w->since_ms = now_ms;
            return WP_AP_AND_STA;                  /* keep the own network up while the home network is tried */
        }
        if (ap_clients > 0) w->since_ms = now_ms;  /* the wait restarts when the last phone leaves */
        return WP_NONE;
    case WP_AP_RETRY:
        if (sta_connected) { w->state = WP_STA_UP; w->since_ms = now_ms; return WP_STA_ONLY; }
        if (elapsed(w, now_ms) >= WP_TRY_MS) { w->state = WP_AP; w->since_ms = now_ms; return WP_AP_ONLY; }
        return WP_NONE;
    }
    return WP_NONE;
}
