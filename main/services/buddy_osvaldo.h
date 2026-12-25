#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "esp_err.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BUDDY_OSVALDO_MAX_PROJECTS 16
#define BUDDY_OSVALDO_PORT         8787
#define BUDDY_OSVALDO_INBOX_MAX    6
#define BUDDY_OSVALDO_REQ_MAX_Q    4
#define BUDDY_OSVALDO_REQ_MAX_OPT  4

typedef enum {
    BUDDY_OSVALDO_EVT_NONE = 0,
    BUDDY_OSVALDO_EVT_QUESTION,
    BUDDY_OSVALDO_EVT_DONE,
    BUDDY_OSVALDO_EVT_ERROR,     // a run ended failed / interrupted
    BUDDY_OSVALDO_EVT_NOTIFY,    // buddy-notify from a script or agent on osvaldo
} buddy_osvaldo_event_t;

typedef enum {
    BUDDY_NOTIFY_INFO = 0,
    BUDDY_NOTIFY_OK,
    BUDDY_NOTIFY_ERROR,
} buddy_osvaldo_notify_level_t;

typedef struct {
    char id[64];
    char title[28];
    bool enabled;
} buddy_osvaldo_project_t;

typedef struct {
    bool reachable;
    char host[24];
    uint8_t cpu_pct;
    uint8_t ram_pct;
    uint16_t running;
    uint16_t waiting;
    char active_title[36];
    char waiting_title[36];
    char done_title[36];
    uint32_t done_age_s;
    uint32_t done_run_s;         // duration of the run that just completed (0 = unknown)
    char error_title[36];        // thread whose run last failed
    uint32_t error_age_s;
    uint32_t question_age_s;     // oldest pending question (0 = none / old server)
    uint32_t run_age_s;          // oldest active run (0 = none / old server)
    int16_t inbox;               // finished threads not yet reviewed in T3 (-1 = unknown / old server)
    char inbox_title[36];        // newest of them
    char waiting_kind[12];       // "question" | "approval" | "auth" ("" = none / old server)
    char error_kind[20];         // T3 failure class of the last error, e.g. "usage_limit"
    char notify_title[64];       // notification behind the latest NOTIFY event
    char notify_source[24];      // who sent it (hostname or --source)
    buddy_osvaldo_notify_level_t notify_level;
    bool notify_silent;          // no chime for it
    uint16_t notes;              // notifications waiting in the inbox
    uint32_t event_seq;
    buddy_osvaldo_event_t last_event;
    bool all_projects;
    size_t project_count;
    buddy_osvaldo_project_t projects[BUDDY_OSVALDO_MAX_PROJECTS];
    uint32_t projects_gen;
} buddy_osvaldo_status_t;

// Threads that need the user, fetched from osvaldo /api/inbox only while the UI wants it.
typedef enum {
    BUDDY_INBOX_QUESTION = 0,
    BUDDY_INBOX_APPROVAL,
    BUDDY_INBOX_AUTH,
    BUDDY_INBOX_ERROR,
    BUDDY_INBOX_DONE,
    BUDDY_INBOX_NOTIFY,          // buddy-notify notification (key = its id; project = source)
} buddy_osvaldo_inbox_kind_t;

typedef struct {
    char id[80];                 // T3 thread id (may be truncated: delegated ids reach ~130 chars)
    char key[16];                // short server handle for /api/request ("" = server without phase 3)
    char title[36];
    char project[24];
    buddy_osvaldo_inbox_kind_t kind;
    buddy_osvaldo_notify_level_t level;  // notifications only
    uint32_t age_s;              // since the question was asked / the run ended
    char text[176];              // last agent message, plain ASCII, truncated
} buddy_osvaldo_inbox_item_t;

typedef enum {
    BUDDY_INBOX_STATE_IDLE = 0,  // never fetched (or not wanted yet)
    BUDDY_INBOX_STATE_LOADING,
    BUDDY_INBOX_STATE_OK,
    BUDDY_INBOX_STATE_ERROR,     // osvaldo unreachable
    BUDDY_INBOX_STATE_UNSUPPORTED, // server without /api/inbox
} buddy_osvaldo_inbox_state_t;

typedef struct {
    buddy_osvaldo_inbox_state_t state;
    uint32_t gen;                // bumps every time the content changes
    uint16_t count;              // total threads needing attention (items holds the first ones)
    size_t item_count;
    buddy_osvaldo_inbox_item_t items[BUDDY_OSVALDO_INBOX_MAX];
} buddy_osvaldo_inbox_t;

// Pending question/approval of one inbox thread (osvaldo /api/request), answerable from the
// device through /api/respond. Loaded on demand while the detail page shows it.
typedef enum {
    BUDDY_REQ_IDLE = 0,
    BUDDY_REQ_LOADING,
    BUDDY_REQ_READY,             // answerable: show options / approve-reject
    BUDDY_REQ_UNANSWERABLE,      // free text, auth, too many options: answer in T3
    BUDDY_REQ_GONE,              // no longer pending (answered elsewhere)
    BUDDY_REQ_SENDING,
    BUDDY_REQ_SENT,
    BUDDY_REQ_STALE,             // the request changed while we were answering
    BUDDY_REQ_ERROR,             // osvaldo/T3 failure (error has a short reason)
} buddy_osvaldo_req_state_t;

typedef struct {
    char label[44];
    char desc[72];
} buddy_osvaldo_req_option_t;

typedef struct {
    char header[28];
    char question[204];
    bool multi;
    uint8_t option_count;
    buddy_osvaldo_req_option_t options[BUDDY_OSVALDO_REQ_MAX_OPT];
} buddy_osvaldo_req_question_t;

typedef struct {
    buddy_osvaldo_req_state_t state;
    uint32_t gen;                // bumps on every change
    char key[16];                // thread key this request belongs to
    char req_key[16];            // identifies the exact pending request (guards stale answers)
    bool approval;               // approval (accept/decline) instead of questions
    bool options;                // questions can be answered with the option buttons
    bool voice;                  // a dictated answer is accepted (single question)
    char prompt[244];            // approval: command / file to approve
    uint8_t question_count;
    buddy_osvaldo_req_question_t questions[BUDDY_OSVALDO_REQ_MAX_Q];
    char error[48];
} buddy_osvaldo_request_t;

#if CONFIG_BUDDY_PLUGIN_T3
// Starts the background Tailscale/HTTP polling service for osvaldo T3 Code telemetry.
esp_err_t buddy_osvaldo_init(void);

// Thread-safe copy of the latest telemetry snapshot.
void buddy_osvaldo_get_status(buddy_osvaldo_status_t *out);

// Lightweight check whether osvaldo is reachable with running or waiting threads.
bool buddy_osvaldo_is_busy(void);

// Non-blocking project scope controls (sync asynchronously to osvaldo /api/scope).
void buddy_osvaldo_set_all_projects(bool all_projects);
void buddy_osvaldo_toggle_project(const char *project_id);

// Inbox: while wanted (Osvaldo page visible) the service refreshes it whenever osvaldo's
// status signature changes, plus every 60 s for the ages. Cheap no-op when not wanted.
void buddy_osvaldo_set_inbox_wanted(bool wanted);
void buddy_osvaldo_get_inbox(buddy_osvaldo_inbox_t *out);

// Request answering (non-blocking; the inbox task does the HTTP). Safe from LVGL callbacks.
// load: fetch the pending request of thread `key`; clear: forget it (detail page closed).
void buddy_osvaldo_request_load(const char *key);
void buddy_osvaldo_request_clear(void);
void buddy_osvaldo_get_request(buddy_osvaldo_request_t *out);
// picks[i] = bitmask of chosen options for question i (bit n = option n); count must match.
bool buddy_osvaldo_request_answer(const uint8_t *picks, size_t count);
bool buddy_osvaldo_request_decide(bool accept);
#else
static inline esp_err_t buddy_osvaldo_init(void) { return ESP_OK; }
static inline void buddy_osvaldo_get_status(buddy_osvaldo_status_t *out) { if (out) memset(out, 0, sizeof(*out)); }
static inline bool buddy_osvaldo_is_busy(void) { return false; }
static inline void buddy_osvaldo_set_all_projects(bool all_projects) { (void)all_projects; }
static inline void buddy_osvaldo_toggle_project(const char *project_id) { (void)project_id; }
static inline void buddy_osvaldo_set_inbox_wanted(bool wanted) { (void)wanted; }
static inline void buddy_osvaldo_get_inbox(buddy_osvaldo_inbox_t *out) { if (out) memset(out, 0, sizeof(*out)); }
static inline void buddy_osvaldo_request_load(const char *key) { (void)key; }
static inline void buddy_osvaldo_request_clear(void) {}
static inline void buddy_osvaldo_get_request(buddy_osvaldo_request_t *out) { if (out) memset(out, 0, sizeof(*out)); }
static inline bool buddy_osvaldo_request_answer(const uint8_t *picks, size_t count) { (void)picks; (void)count; return false; }
static inline bool buddy_osvaldo_request_decide(bool accept) { (void)accept; return false; }
#endif

// Dictation (phase 4): the device records 16 kHz mono int16, osvaldo transcribes it with T3's
// speech model, the user reviews the text, and only then it is sent as the answer of the
// thread's pending question or as a new message to the thread.
typedef enum {
    BUDDY_VOICE_IDLE = 0,
    BUDDY_VOICE_TRANSCRIBING,
    BUDDY_VOICE_REVIEW,          // text ready for "Enviar"
    BUDDY_VOICE_EMPTY,           // nothing understood
    BUDDY_VOICE_SENDING,
    BUDDY_VOICE_SENT,
    BUDDY_VOICE_ERROR,           // error has a short reason
} buddy_osvaldo_voice_state_t;

typedef struct {
    buddy_osvaldo_voice_state_t state;
    uint32_t gen;
    char key[16];
    char voice_id[16];
    char text[404];              // ASCII transcript as shown (osvaldo keeps the original)
    char error[48];
} buddy_osvaldo_voice_t;

// pcm must stay valid until the state leaves TRANSCRIBING (the inbox task uploads it).
// key: the thread key, or BUDDY_OSVALDO_VOICE_NEW_KEY when dictating a new thread.
#define BUDDY_OSVALDO_VOICE_NEW_KEY "new"
typedef void (*buddy_osvaldo_wake_cb_t)(void);

#if CONFIG_BUDDY_PLUGIN_T3
void buddy_osvaldo_voice_transcribe(const char *key, const int16_t *pcm, size_t samples);
// Sends the reviewed transcript: as_answer -> pending question (req_key), else a message.
bool buddy_osvaldo_voice_send(bool as_answer, const char *req_key);
// Sends the reviewed transcript as the first message of a new thread in project_id (osvaldo
// starts it in a fresh worktree of the project's default branch).
bool buddy_osvaldo_voice_send_new(const char *project_id);

// Drops a notification (inbox item key) on osvaldo; non-blocking, safe from LVGL callbacks.
// The item leaves the local inbox as soon as osvaldo confirms.
void buddy_osvaldo_notify_dismiss(const char *key);
// Drops all notifications currently in the inbox on osvaldo; non-blocking.
void buddy_osvaldo_notify_dismiss_all(void);
void buddy_osvaldo_voice_clear(void);
void buddy_osvaldo_get_voice(buddy_osvaldo_voice_t *out);

// Optional wake callback invoked when an alert or new active work arrives from osvaldo.
void buddy_osvaldo_register_wake_cb(buddy_osvaldo_wake_cb_t cb);

// Pause/resume background HTTP polling for Night Mode. When paused=true, the polling task
// finishes its current request, flushes pending batlog samples once while Tailscale is still up,
// and parks until paused=false. Poll buddy_osvaldo_is_paused() before tearing down Tailscale.
void buddy_osvaldo_set_paused(bool paused);
bool buddy_osvaldo_is_paused(void);
#else
static inline void buddy_osvaldo_voice_transcribe(const char *key, const int16_t *pcm, size_t samples) { (void)key; (void)pcm; (void)samples; }
static inline bool buddy_osvaldo_voice_send(bool as_answer, const char *req_key) { (void)as_answer; (void)req_key; return false; }
static inline bool buddy_osvaldo_voice_send_new(const char *project_id) { (void)project_id; return false; }
static inline void buddy_osvaldo_notify_dismiss(const char *key) { (void)key; }
static inline void buddy_osvaldo_notify_dismiss_all(void) {}
static inline void buddy_osvaldo_voice_clear(void) {}
static inline void buddy_osvaldo_get_voice(buddy_osvaldo_voice_t *out) { if (out) memset(out, 0, sizeof(*out)); }
static inline void buddy_osvaldo_register_wake_cb(buddy_osvaldo_wake_cb_t cb) { (void)cb; }
static inline void buddy_osvaldo_set_paused(bool paused) { (void)paused; }
static inline bool buddy_osvaldo_is_paused(void) { return true; }
#endif

#ifdef __cplusplus
}
#endif
