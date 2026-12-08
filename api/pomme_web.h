/*
 * pomme_web.h: a small C API over WPE WebKit for pomme.
 *
 * pomme draws iOS web views with WebKit, but never touches WebKit's own API
 * or internals: it loads libpomme-web at run time and calls only the
 * functions below. That keeps WebKit (LGPL) a separately loaded shared
 * library and lets this repository move to a new WebKit release without
 * changes in pomme.
 *
 * Threading: WebKit runs on a thread of its own, started by
 * pomme_web_init. Every function may be called from any thread; calls are
 * queued to the WebKit thread and return at once. Events are delivered to a
 * view's callback on the WebKit thread, and the pointers in an event are
 * only valid during the call, so copy what you keep.
 *
 * Coordinates and sizes are in points (CSS pixels); frames are in device
 * pixels (points times the scale).
 */
#ifndef POMME_WEB_H
#define POMME_WEB_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#define POMME_WEB_API __declspec(dllexport)
#else
#define POMME_WEB_API __attribute__((visibility("default")))
#endif

/* Bumped when a function or struct changes incompatibly. pomme checks it
 * after loading the library. */
#define POMME_WEB_ABI_VERSION 1

typedef struct pomme_web_view pomme_web_view;

typedef enum {
    /* A new frame: `pixels` holds `width` x `height` device pixels,
     * premultiplied BGRA (B, G, R, A bytes in memory), `stride` bytes per
     * row. */
    POMME_WEB_EVENT_FRAME = 1,
    /* The page's state changed. `text` is the URL, `title` the title,
     * `number` the estimated load progress (0 to 1), and `flags` holds
     * POMME_WEB_STATE_* bits. */
    POMME_WEB_EVENT_STATE = 2,
    /* A navigation moved on: `id` names it (see pomme_web_view_load_uri),
     * `phase` is a POMME_WEB_NAVIGATION_* value and `text` the URL. A
     * failed navigation has `error_code` and `error_domain` set and its
     * message in `title`. */
    POMME_WEB_EVENT_NAVIGATION = 3,
    /* A script finished: `id` is what pomme_web_view_evaluate_js returned.
     * On success `text` is the result as JSON, or NULL for undefined; on
     * failure `text` is NULL, `error_code` is nonzero and `title` holds the
     * message. */
    POMME_WEB_EVENT_SCRIPT_RESULT = 4,
    /* The page called window.webkit.messageHandlers[name].postMessage(body).
     * `name` is the handler's name and `text` the body as JSON. For a
     * handler added with pomme_web_view_add_message_handler_with_reply,
     * `id` is non-zero and the page's promise waits for
     * pomme_web_script_message_reply with that id. */
    POMME_WEB_EVENT_SCRIPT_MESSAGE = 5,
    /* The web content process went away; the view shows nothing until the
     * next load. */
    POMME_WEB_EVENT_PROCESS_TERMINATED = 6,
    /* The page asked for a URL in a scheme the view handles (see
     * pomme_web_view_register_scheme), for itself or for a subresource.
     * `id` names the request, `text` is the URL, `name` the HTTP method and
     * `title` the request's headers, one "Name: value" per line. Answer it
     * once, from any thread, with pomme_web_scheme_request_finish or
     * pomme_web_scheme_request_fail. */
    POMME_WEB_EVENT_SCHEME_REQUEST = 7,
} pomme_web_event_kind;

enum {
    POMME_WEB_STATE_LOADING = 1 << 0,
    POMME_WEB_STATE_CAN_GO_BACK = 1 << 1,
    POMME_WEB_STATE_CAN_GO_FORWARD = 1 << 2,
    POMME_WEB_STATE_SECURE = 1 << 3,
};

typedef enum {
    POMME_WEB_NAVIGATION_STARTED = 1,
    POMME_WEB_NAVIGATION_REDIRECTED = 2,
    POMME_WEB_NAVIGATION_COMMITTED = 3,
    POMME_WEB_NAVIGATION_FINISHED = 4,
    POMME_WEB_NAVIGATION_FAILED = 5,
} pomme_web_navigation_phase;

typedef struct {
    uint32_t kind;
    uint32_t phase;
    uint64_t id;
    uint32_t flags;
    int32_t error_code;
    const char *error_domain;
    const char *text;
    const char *title;
    const char *name;
    double number;
    const uint8_t *pixels;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
} pomme_web_event;

typedef void (*pomme_web_callback)(void *user_data, const pomme_web_event *event);

typedef enum {
    POMME_WEB_TOUCH_DOWN = 0,
    POMME_WEB_TOUCH_MOVE = 1,
    POMME_WEB_TOUCH_UP = 2,
    POMME_WEB_TOUCH_CANCEL = 3,
} pomme_web_touch_phase;

typedef struct {
    uint32_t struct_size; /* sizeof(pomme_web_view_options) */
    uint32_t width;       /* points */
    uint32_t height;      /* points */
    double scale;         /* device pixels per point */
    const char *user_agent;    /* NULL for WebKit's default */
    uint32_t transparent;      /* nonzero: no default white background */
    uint32_t javascript_disabled;
} pomme_web_view_options;

/* POMME_WEB_ABI_VERSION of the loaded library. */
POMME_WEB_API uint32_t pomme_web_abi_version(void);

/* The WebKit version the library was built from, such as "2.54.4". */
POMME_WEB_API const char *pomme_web_webkit_version(void);

/* Starts WebKit's thread. `data_dir` keeps cookies, local storage and
 * caches between runs; NULL keeps everything in memory. Returns 0 on
 * success. Later calls do nothing and return 0. On failure, returns -1 and,
 * if `error` is not NULL, sets it to a message to free with
 * pomme_web_free_string. */
POMME_WEB_API int pomme_web_init(const char *data_dir, char **error);

POMME_WEB_API void pomme_web_free_string(char *s);

/* Creates a view. `callback` gets its events until pomme_web_view_free. */
POMME_WEB_API pomme_web_view *pomme_web_view_new(const pomme_web_view_options *options,
                                                 pomme_web_callback callback,
                                                 void *user_data);

/* Destroys a view. No callback runs for it after this returns. */
POMME_WEB_API void pomme_web_view_free(pomme_web_view *view);

POMME_WEB_API void pomme_web_view_set_size(pomme_web_view *view, uint32_t width,
                                           uint32_t height, double scale);

/* Loading. Each returns the id its navigation events will carry. */
POMME_WEB_API uint64_t pomme_web_view_load_uri(pomme_web_view *view, const char *uri);
POMME_WEB_API uint64_t pomme_web_view_load_html(pomme_web_view *view, const char *html,
                                                const char *base_uri);
POMME_WEB_API uint64_t pomme_web_view_load_data(pomme_web_view *view, const void *data,
                                                size_t length, const char *mime_type,
                                                const char *encoding, const char *base_uri);
POMME_WEB_API uint64_t pomme_web_view_reload(pomme_web_view *view);
POMME_WEB_API uint64_t pomme_web_view_go_back(pomme_web_view *view);
POMME_WEB_API uint64_t pomme_web_view_go_forward(pomme_web_view *view);
POMME_WEB_API void pomme_web_view_stop(pomme_web_view *view);

/* App-provided URL schemes, as WKURLSchemeHandler does them on iOS: once
 * a view registers `scheme`, every URL in it that the view loads, the page
 * itself or anything in it, comes to the view's callback as a
 * SCHEME_REQUEST event, and what the answer holds is loaded as if from the
 * network. So a page loaded this way has a back-forward list entry, as one
 * loaded with pomme_web_view_load_data does not. WebKit's own schemes
 * (http, https, file, data, about, blob and the like) can't be taken
 * over. Returns 0, or -1 if `scheme` can't be registered. Waits for
 * WebKit's thread, so don't call it while blocking that thread's events. */
POMME_WEB_API int pomme_web_view_register_scheme(pomme_web_view *view, const char *scheme);

/* Answers a SCHEME_REQUEST with `length` bytes of `data`. `status` is the
 * HTTP status (0 means 200), `mime_type` may be NULL, and `headers` is
 * NULL or one "Name: value" per line. */
POMME_WEB_API void pomme_web_scheme_request_finish(uint64_t id, int status,
                                                   const char *mime_type,
                                                   const char *headers, const void *data,
                                                   size_t length);

/* Fails a SCHEME_REQUEST: its load fails with `message`, `code` and
 * `domain` (NULL for pomme's own). */
POMME_WEB_API void pomme_web_scheme_request_fail(uint64_t id, int32_t code,
                                                 const char *domain, const char *message);

/* Runs `script` in the main frame. `world` names an isolated content world,
 * NULL for the page's own. Returns the id of the SCRIPT_RESULT event. */
POMME_WEB_API uint64_t pomme_web_view_evaluate_js(pomme_web_view *view, const char *script,
                                                  const char *world);

/* Runs `body` as the body of an async function in the main frame and
 * reports, in a SCRIPT_RESULT event, the value its promise settles with, or
 * the error it rejects with. `world` is as for pomme_web_view_evaluate_js. */
POMME_WEB_API uint64_t pomme_web_view_call_async_js(pomme_web_view *view, const char *body,
                                                    const char *world);

/* User scripts run in every page loaded after they are added. */
POMME_WEB_API void pomme_web_view_add_user_script(pomme_web_view *view, const char *source,
                                                  int at_document_end, int main_frame_only);
POMME_WEB_API void pomme_web_view_remove_all_user_scripts(pomme_web_view *view);

/* Makes window.webkit.messageHandlers[name] available to pages. */
POMME_WEB_API void pomme_web_view_add_message_handler(pomme_web_view *view, const char *name);
/* Like pomme_web_view_add_message_handler, but postMessage returns a
 * promise that settles with the app's reply. */
POMME_WEB_API void pomme_web_view_add_message_handler_with_reply(pomme_web_view *view,
                                                                 const char *name);
/* Answers a SCRIPT_MESSAGE whose `id` is non-zero, from any thread: the
 * page's promise resolves with `json` (a JSON value; NULL for undefined),
 * or rejects with `error` when that is not NULL. */
POMME_WEB_API void pomme_web_script_message_reply(uint64_t id, const char *json,
                                                  const char *error);
POMME_WEB_API void pomme_web_view_remove_message_handler(pomme_web_view *view,
                                                         const char *name);

/* Input, in points from the view's top left. */
POMME_WEB_API void pomme_web_view_touch(pomme_web_view *view, pomme_web_touch_phase phase,
                                        uint32_t touch_id, double x, double y);
POMME_WEB_API void pomme_web_view_scroll(pomme_web_view *view, double x, double y,
                                         double delta_x, double delta_y);
/* `keyval` is an XKB keysym, such as 0xff0d for Return. */
POMME_WEB_API void pomme_web_view_key(pomme_web_view *view, uint32_t keyval, int pressed);
/* Types `text` into the focused element. */
POMME_WEB_API void pomme_web_view_insert_text(pomme_web_view *view, const char *text);

#ifdef __cplusplus
}
#endif

#endif
