/* wifipolicy: decides when the C3 is a station on the home network and when it is its own access point
 * (spec 2026-12-04, section 5). Pure logic with no WiFi calls and no clock of its own: the caller reports what it
 * sees and does what the returned action says. */
#pragma once
#include <stdint.h>

#define WP_TRY_MS 10000        /* how long one attempt to join the home network may take */
#define WP_LOST_MS 5000        /* the home network may be gone this long before the camera opens its own network */
#define WP_RETRY_MS 120000     /* in own-network mode: retry the home network this often, if nobody is connected */

typedef enum { WP_NONE = 0, WP_STA_ONLY, WP_AP_ONLY, WP_AP_AND_STA } wp_action_t;
typedef enum { WP_TRY_STA, WP_STA_UP, WP_AP, WP_AP_RETRY } wp_state_t;

typedef struct {
    wp_state_t state;
    int sta_configured;        /* a home network name was set */
    uint32_t since_ms;         /* when the current state or the current wait began */
} wp_t;

/* Returns the first action to take (join the home network, or open the camera's own network when none is set). */
wp_action_t wp_start(wp_t *w, int sta_configured, uint32_t now_ms);
wp_action_t wp_step(wp_t *w, uint32_t now_ms, int sta_connected, int ap_clients);
