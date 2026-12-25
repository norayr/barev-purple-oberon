/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include <glib.h>
#include <gmodule.h>
#include <libpurple/account.h>
#include <libpurple/accountopt.h>
#include <libpurple/blist.h>
#include <libpurple/buddyicon.h>
#include <libpurple/imgstore.h>
#include <libpurple/connection.h>
#include <libpurple/core.h>
#include <libpurple/debug.h>
#include <libpurple/eventloop.h>
#include <libpurple/notify.h>
#include <libpurple/plugin.h>
#include <libpurple/prefs.h>
#include <libpurple/prpl.h>
#include <libpurple/status.h>
#include <libpurple/server.h>
#include <libpurple/util.h>
#include <libpurple/value.h>
#include <libpurple/version.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>

#include "runtime.h"
#include "transfers.h"
#include "Heap.h"
#include "BarevAddress.h"
#include "BarevStream.h"
#include "BarevStanzas.h"
#include "BarevAvatar.h"
#include "BarevNetwork.h"
#include "BarevIO.h"
#include "BarevImages.h"
#include "BarevPictures.h"
#include "BarevContactQR.h"
#include "BarevIdentity.h"
#include "BarevPeerPins.h"
#include "BarevTLS.h"
#include "BarevPublishAccounts.h"
#include "pin-ui.h"
#include "security-ui.h"
#include "image-ui.h"
#include "protocol-constants.h"
#include "dbus-api.h"
#include "post-io.h"
#ifdef BAREV_PROTOCOL_TEST
#include "protocol-test.h"
#include "TestBarev.h"
#endif

_Static_assert(sizeof(INT32) == 4 && sizeof(BOOLEAN) == 1, "VOC scalar ABI mismatch");
_Static_assert(sizeof(struct in6_addr) == 16, "IPv6 address ABI mismatch");
_Static_assert(BarevStream_securityDisconnected == BAREV_SECURITY_DISCONNECTED &&
    BarevStream_securityConnecting == BAREV_SECURITY_CONNECTING &&
    BarevStream_securityLegacy == BAREV_SECURITY_LEGACY &&
    BarevStream_securityAuthenticated == BAREV_SECURITY_AUTHENTICATED, "Security UI state mismatch");

#define CONTACTS BarevNetwork_maxContacts
#define CONNECTIONS BarevNetwork_maxSockets
#define DEFAULT_PORT BarevNetwork_defaultPort
#define BAREV_VERSION "0.6.3"

typedef struct Account Account;
typedef struct Pipe Pipe;
typedef struct {
    char *jid;
    int32_t index;
    int32_t status, typing, security;
    char *message;
} Contact;
struct Account {
    PurpleAccount *purple;
    int32_t handle;
    int listener, port;
    guint listener_watch, timer;
    char address[INET6_ADDRSTRLEN];
    char identity_id[65];
    struct in6_addr native;
    Contact contacts[CONTACTS];
    GList *pipes;
    unsigned refs;
    gboolean closing;
    gboolean listed;
    BarevTransfers *transfers;
    BarevImageUI *images;
    BarevIdentity_Key identity;
    BarevPinUI *pins;
    BarevSecurityUI *security;
    char *identity_profile;
    int32_t publishing;
    BarevDBusCall *publishing_call;
    const BarevDBusRequest *publishing_request;
    gboolean waiting_profile;
    gint64 waiting_since;
};
struct Pipe {
    Account *account;
    Contact *expected;
    int fd;
    int32_t handle, policy, tls;
    guint read_watch, write_watch;
    gboolean connecting, incoming;
    char remote[INET6_ADDRSTRLEN];
    int32_t remote_port;
};

static GList *accounts;
static BarevDBus *dbus_service;
static guint publishing_timer;
static gboolean publishing_stopping;
static unsigned pipe_count;
#ifdef BAREV_PROTOCOL_TEST
static char fixture_local[40], fixture_peer[40];
static gint64 fixture_clock = -1;
static gboolean fixture_publishing_pause;
static gboolean fixture_profile_hold;
#endif

static gint64 native_now(void)
{
#ifdef BAREV_PROTOCOL_TEST
    if (fixture_clock >= 0) return fixture_clock;
#endif
    return g_get_monotonic_time();
}

static gboolean enter(HostFrame *frame) { return BarevRuntime_Enter(frame); }
static void leave(HostFrame *frame) { BarevRuntime_Leave(frame); }

static gboolean dbus_accounts(void *owner, BarevDBusAddAccount add, void *sink)
{
    GList *item;
    (void)owner;
    if (depth) return FALSE;
    for (item = accounts; item; item = item->next) {
        Account *account = item->data;
        if (!account->closing && account->listed && !add(sink, account->identity_id,
            purple_account_get_username(account->purple), account->address)) return FALSE;
    }
    return TRUE;
}
void BarevPlugin_Initialize(void) { BarevIO__init(); BarevStream__init(); BarevPictures__init(); BarevContactQR__init(); BarevIdentity__init(); BarevPeerPins__init(); BarevTLS__init(); BarevPublishAccounts__init(); }
static gboolean protocol_idle(void) { return accounts == NULL && pipe_count == 0 && BarevTransfers_Idle() && BarevIO_Idle() && BarevTLS_Idle(); }
gboolean BarevPlugin_Idle(void) { return protocol_idle() && !publishing_timer && BarevPublishAccounts_Idle() && BarevDBus_Idle(); }
void BarevPlugin_Shutdown(void)
{
    HostFrame frame;
    if (!initialized || closed) return;
    if (!BarevPlugin_Idle() || depth || !enter(&frame)) g_error("Cannot destroy an active Barev runtime");
    Heap_FINALL();
    leave(&frame);
    BarevRuntime_Release();
}

static void account_ref(Account *account) { ++account->refs; }
static void account_unref(Account *account)
{
    unsigned index;
    if (--account->refs) return;
    for (index = 0; index < CONTACTS; ++index) {
        g_free(account->contacts[index].jid);
        g_free(account->contacts[index].message);
    }
    g_free(account->identity_profile);
    g_free(account);
}

static gboolean publishing_marker(Account *account)
{
    HostFrame frame;
    gboolean needed, marked;
    if (account->closing || !account->publishing || !enter(&frame)) return FALSE;
    needed = BarevPublishAccounts_NeedsMarker(account->publishing, account->handle) != 0;
    leave(&frame);
    if (!needed) return TRUE;
    purple_account_set_string(account->purple, "barev_publishing", "initialized");
    if (account->closing || !enter(&frame)) return FALSE;
    marked = BarevPublishAccounts_Marked(account->publishing, account->handle) != 0;
    leave(&frame); return marked;
}

static gboolean publishing_row(BarevDBusCall *call, BarevPost_Post post)
{
    BarevPost_Header header;
    CHAR body[16385];
    BarevDBusPost row;
    if (!BarevPost_Describe(post, &header, BarevPost_Header__typ) || !BarevPost_Content(post, body, sizeof(body))) return FALSE;
    row = (BarevDBusPost){(char *)header.itemID, (char *)header.id, (char *)header.author,
        (char *)header.title, (char *)body, (char *)header.published, (char *)header.updated, (char *)header.replyTo};
    return BarevDBus_AddPost(call, &row);
}

static void publishing_finish(Account *account, const BarevDBusRequest *request, BarevDBusCall *call, unsigned status)
{
    static const char *states[] = {"unavailable", "loading", "uninitialized", "ready", "unavailable", "saving"};
    HostFrame frame;
    BarevPost_Header header;
    BarevPostStore_NodeInfo info;
    BarevPostStore_Page page = NULL;
    BarevPost_Post post;
    CHAR next[65] = "";
    const char *first = NULL, *second = NULL;
    int32_t state, index;
    if (account->closing) status = BAREV_DBUS_UNAVAILABLE;
    if (!status && !enter(&frame)) status = BAREV_DBUS_UNAVAILABLE;
    else if (!status) {
        state = BarevPublishAccounts_State(account->publishing, account->handle);
        if (request->method == BAREV_DBUS_STATE) first = states[state >= 1 && state <= 5 ? state : 0];
        else if (request->method == BAREV_DBUS_PUBLISH) {
            post = BarevPublishAccounts_Get(account->publishing, account->handle,
                (CHAR *)request->node, strlen(request->node)+1, (CHAR *)request->token, strlen(request->token)+1);
            if (!BarevPost_Describe(post, &header, BarevPost_Header__typ)) status = BAREV_DBUS_UNAVAILABLE;
            else { first = (char *)header.itemID; second = (char *)header.id; }
        } else if (request->method == BAREV_DBUS_DESTINATIONS || request->method == BAREV_DBUS_POSTS || request->method == BAREV_DBUS_POST) {
            if (state != BarevPublishAccounts_ready && state != BarevPublishAccounts_saving) status = BAREV_DBUS_UNAVAILABLE;
            else if (request->method == BAREV_DBUS_DESTINATIONS) {
                for (index = 0; BarevPublishAccounts_Node(account->publishing, account->handle, index, &info, BarevPostStore_NodeInfo__typ); ++index)
                    if (!BarevDBus_AddDestination(call, (char *)info.name, (char *)info.title, info.model)) { status = BAREV_DBUS_UNAVAILABLE; break; }
            } else if (request->method == BAREV_DBUS_POST) {
                post = BarevPublishAccounts_Get(account->publishing, account->handle,
                    (CHAR *)request->node, strlen(request->node)+1, (CHAR *)request->item, strlen(request->item)+1);
                if (!post) status = BAREV_DBUS_MISSING;
                else if (!publishing_row(call, post)) status = BAREV_DBUS_UNAVAILABLE;
            } else {
                status = BarevPublishAccounts_Page(account->publishing, account->handle,
                    (CHAR *)request->client, strlen(request->client)+1, (CHAR *)request->node, strlen(request->node)+1,
                    (CHAR *)request->cursor, strlen(request->cursor)+1, request->maximum,
                    (int32_t)((native_now()/1000000) % INT32_MAX), &page, next, sizeof(next));
                if (!status) for (index = 0; index < BarevPostStore_PageSize(page); ++index)
                    if (!publishing_row(call, BarevPostStore_PagePost(page, index))) { status = BAREV_DBUS_UNAVAILABLE; break; }
                first = (char *)next;
            }
        }
        leave(&frame);
    }
    BarevDBus_Complete(call, status, first, second); BarevDBus_Release(call);
}

static unsigned publishing_action(Account *account, const BarevDBusRequest *request)
{
    HostFrame frame;
    BarevFeedAccess_Name names[128];
    unsigned status = BAREV_DBUS_OKAY, i;
    if (request->method == BAREV_DBUS_CREATE) {
        if (request->name_count > G_N_ELEMENTS(names)) return BAREV_DBUS_INVALID;
        memset(names, 0, sizeof(names));
        for (i = 0; i < request->name_count; ++i) {
            if (strlen(request->names[i]) >= sizeof(names[i])) return BAREV_DBUS_INVALID;
            memcpy(names[i], request->names[i], strlen(request->names[i])+1);
        }
    }
    if (account->closing || !enter(&frame)) return BAREV_DBUS_UNAVAILABLE;
    switch (request->method) {
    case BAREV_DBUS_INITIALIZE: status = BarevPublishAccounts_Initialize(account->publishing, account->handle); break;
    case BAREV_DBUS_RELOAD: status = BarevPublishAccounts_Reload(account->publishing, account->handle); break;
    case BAREV_DBUS_CREATE:
        status = BarevPublishAccounts_Create(account->publishing, account->handle,
            (CHAR *)request->node, strlen(request->node)+1, (CHAR *)request->title, strlen(request->title)+1,
            request->model, names, G_N_ELEMENTS(names), request->name_count); break;
    case BAREV_DBUS_PUBLISH:
        status = BarevPublishAccounts_Publish(account->publishing, account->handle,
            (CHAR *)request->node, strlen(request->node)+1, (CHAR *)request->token, strlen(request->token)+1,
            (CHAR *)request->title, strlen(request->title)+1, (CHAR *)request->text, strlen(request->text)+1,
            (CHAR *)request->parent, strlen(request->parent)+1, (INT64)time(NULL)); break;
    default: break;
    }
    leave(&frame); return status;
}

static void dbus_publishing(void *owner, const BarevDBusRequest *request, BarevDBusCall *call)
{
    GList *item;
    Account *account = NULL;
    HostFrame frame;
    unsigned status;
    (void)owner;
    if (depth || g_thread_self() != owner_thread || publishing_stopping) goto unavailable;
    for (item = accounts; item; item = item->next) {
        Account *candidate = item->data;
        if (!candidate->closing && candidate->listed && !strcmp(candidate->identity_id, request->account)) {
            if (account) goto unavailable;
            account = candidate;
        }
    }
    if (!account) { BarevDBus_Complete(call, BAREV_DBUS_MISSING, NULL, NULL); BarevDBus_Release(call); return; }
    account_ref(account);
    if (!account->publishing && enter(&frame)) {
        char *author = g_strdup_printf("%s@%s", purple_account_get_username(account->purple), account->address);
        account->publishing = BarevPublishAccounts_Open(account->handle,
            (CHAR *)account->identity_profile, strlen(account->identity_profile)+1,
            (CHAR *)account->identity_id, sizeof(account->identity_id), (CHAR *)author, strlen(author)+1,
            !strcmp(purple_account_get_string(account->purple, "barev_publishing", ""), "initialized"));
        g_free(author); leave(&frame);
    }
    if (!account->publishing) status = BAREV_DBUS_BUSY;
    else if (!publishing_marker(account)) status = BAREV_DBUS_UNAVAILABLE;
    else {
        status = publishing_action(account, request);
        if (status == BarevPublishAccounts_markerRequired) {
            status = publishing_marker(account) ? publishing_action(account, request) : BAREV_DBUS_UNAVAILABLE;
        }
    }
    if (status == BAREV_DBUS_PENDING) {
        account->publishing_call = call; account->publishing_request = request;
    } else publishing_finish(account, request, call, status);
    account_unref(account); return;
unavailable:
    BarevDBus_Complete(call, BAREV_DBUS_UNAVAILABLE, NULL, NULL); BarevDBus_Release(call);
}

static void publishing_close(Account *account)
{
    BarevDBusCall *call = account->publishing_call;
    account->publishing_call = NULL; account->publishing_request = NULL;
    if (account->publishing) BarevPublishAccounts_Close(account->publishing, account->handle);
    account->publishing = 0;
    if (call) { BarevDBus_Complete(call, BAREV_DBUS_UNAVAILABLE, NULL, NULL); BarevDBus_Release(call); }
}

static gboolean publishing_tick(gpointer data)
{
    Account *snapshot[BarevPublishAccounts_maxAccounts];
    GList *item;
    unsigned count = 0, i;
    (void)data;
    if (publishing_stopping) { publishing_timer = 0; return FALSE; }
#ifdef BAREV_PROTOCOL_TEST
    if (fixture_publishing_pause) return TRUE;
#endif
    if (depth || g_thread_self() != owner_thread) return TRUE;
    for (item = accounts; item && count < G_N_ELEMENTS(snapshot); item = item->next) {
        Account *account = item->data;
        if (!account->closing && account->publishing) { account_ref(account); snapshot[count++] = account; }
    }
    for (i = 0; i < count; ++i) {
        Account *account = snapshot[i];
        HostFrame frame;
        BOOLEAN changed = 0;
        unsigned status = BAREV_DBUS_PENDING;
        if (!account->closing && enter(&frame)) {
            if (BarevPublishAccounts_Busy(account->publishing, account->handle))
                status = BarevPublishAccounts_Poll(account->publishing, account->handle, &changed);
            leave(&frame);
        }
        if (!account->closing && status != BAREV_DBUS_PENDING) {
            BarevDBusCall *call = account->publishing_call;
            const BarevDBusRequest *request = account->publishing_request;
            account->publishing_call = NULL; account->publishing_request = NULL;
            if (!publishing_marker(account)) status = BAREV_DBUS_UNAVAILABLE;
            if (call) publishing_finish(account, request, call, status);
            if (!account->closing && status == BAREV_DBUS_OKAY && changed)
                BarevDBus_PublishingChanged(dbus_service, account->identity_id);
        }
        account_unref(account);
    }
    return TRUE;
}

static void remove_input(guint *source)
{
    guint id = *source;
    *source = 0;
    if (!id) return;
    purple_debug_misc("voc-barev", "Removing input source %u\n", id);
    purple_input_remove(id);
}

/* Keep the account rooted if the host cannot confirm timer removal. The
 * timer's next invocation retires it without entering protocol state. */
static void retire_account(Account *account)
{
    account->closing = TRUE;
    if (account->timer) purple_debug_misc("voc-barev", "Removing timer source %u\n", account->timer);
    if (account->timer && !purple_timeout_remove(account->timer)) {
        if (!g_list_find(accounts, account)) accounts = g_list_prepend(accounts, account);
        return;
    }
    account->timer = 0;
    accounts = g_list_remove(accounts, account);
    account_unref(account);
}

static gboolean local_address(PurpleAccount *purple, char *text, struct in6_addr *native)
{
    const char *configured = purple_account_get_string(purple, "local_ipv6", "");
    struct ifaddrs *list, *item;
    BarevAddress_Selection selection;
    CHAR chosen[16];
#ifdef BAREV_PROTOCOL_TEST
    if (*fixture_local) {
        g_strlcpy(text, fixture_local, INET6_ADDRSTRLEN);
        return inet_pton(AF_INET6, "::1", native) == 1;
    }
#endif
    if (!BarevAddress_BeginSelection(&selection, BarevAddress_Selection__typ, (CHAR *)configured, strlen(configured)+1)) return FALSE;
    if (BarevAddress_NeedCandidates(&selection, BarevAddress_Selection__typ)) {
        if (getifaddrs(&list) != 0) return FALSE;
        for (item = list; item; item = item->ifa_next) {
            const struct sockaddr_in6 *address;
            if (!item->ifa_addr || item->ifa_addr->sa_family != AF_INET6) continue;
            address = (const struct sockaddr_in6 *)item->ifa_addr;
            BarevAddress_Consider(&selection, BarevAddress_Selection__typ,
                (CHAR *)&address->sin6_addr, sizeof(address->sin6_addr), address->sin6_scope_id);
        }
        freeifaddrs(list);
    }
    if (!BarevAddress_Selected(&selection, BarevAddress_Selection__typ, chosen) ||
        !BarevAddress_Format(chosen, (CHAR *)text, INET6_ADDRSTRLEN)) return FALSE;
    memcpy(native, chosen, sizeof(chosen));
    return TRUE;
}

/* Return binary-validated socket endpoints; production has no address override. */
static gboolean endpoints(Pipe *pipe, char *peer, char *local)
{
    CHAR peer_ip[16], local_ip[16];
    INT64 local_scope, peer_scope;
    INT32 local_port, peer_port;
    if (!BarevIO_Local(pipe->fd, local_ip, sizeof(local_ip), &local_scope, &local_port) ||
        !BarevIO_Peer(pipe->fd, peer_ip, sizeof(peer_ip), &peer_scope, &peer_port)) return FALSE;
    /* TLS takes ownership of the socket and can close it before reporting failure. */
    pipe->remote_port = peer_port;
#ifdef BAREV_PROTOCOL_TEST
    if (*fixture_local && !memcmp(peer_ip, &in6addr_loopback, 16) && !memcmp(local_ip, &in6addr_loopback, 16)) {
        if (!BarevAddress_ParseIP((CHAR *)fixture_peer, strlen(fixture_peer)+1, peer_ip) ||
            !BarevAddress_ParseIP((CHAR *)fixture_local, strlen(fixture_local)+1, local_ip)) return FALSE;
    }
#endif
    return BarevNetwork_SocketEndpoints(pipe->policy, local_ip, sizeof(local_ip), peer_ip, sizeof(peer_ip),
               local_scope, peer_scope) &&
        BarevAddress_Format(peer_ip, (CHAR *)peer, INET6_ADDRSTRLEN) &&
        BarevAddress_Format(local_ip, (CHAR *)local, INET6_ADDRSTRLEN);
}

static gboolean canonical(const char *input, char *output)
{
    CHAR ip[16];
    if (!input || strlen(input) >= 384 || !g_utf8_validate(input, -1, NULL)) return FALSE;
    return BarevAddress_Identity((CHAR *)input, strlen(input)+1, (CHAR *)output, 384, ip) != 0;
}

static const char *status_id(int32_t status)
{
    switch (status) {
    case BarevStanzas_available: return "available";
    case BarevStanzas_away: return "away";
    case BarevStanzas_dnd: return "dnd";
    case BarevStanzas_extendedAway: return "xa";
    case BarevStanzas_chat: return "available";
    default: return "offline";
    }
}

static Contact *find_contact(Account *account, const char *name);
static void image_sync(Account *account);

static int security_describe(void *owner, const char *who, char fingerprint[72])
{
    Account *account = owner;
    HostFrame frame;
    Contact *contact;
    char name[384];
    int result = BAREV_SECURITY_DISCONNECTED;
    fingerprint[0] = 0;
    if (account->closing || !enter(&frame)) return result;
    if (canonical(who, name) && (contact = find_contact(account, name)))
        result = BarevStream_ContactSecurity(account->handle, contact->index, (CHAR *)fingerprint, 72);
    leave(&frame);
    return result;
}

static const char *avatar_notice(INT32 notice)
{
    switch (notice) {
    case BarevStream_avatarRequested: return "requesting peer vCard";
    case BarevStream_avatarReceived: return "received and checksum verified";
    case BarevStream_avatarRemoved: return "peer removed image";
    case BarevStream_avatarRejected: return "rejected vCard image: unsupported format, limits or malformed data";
    case BarevStream_avatarMismatch: return "rejected checksum mismatch";
    case BarevStream_avatarExpired: return "vCard request expired";
    case BarevStream_avatarQueueFull: return "pending image budget full";
    case BarevStream_avatarSuperseded: return "ignored superseded vCard result";
    case BarevStream_avatarError: return "peer returned vCard error";
    default: return "unknown state";
    }
}

static const char *security_name(int state)
{
    switch (state) {
    case BAREV_SECURITY_CONNECTING: return "connecting";
    case BAREV_SECURITY_LEGACY: return "legacy (not authenticated)";
    case BAREV_SECURITY_AUTHENTICATED: return "pinned identity authenticated";
    default: return "disconnected";
    }
}

static void sync_contacts(Account *account)
{
    unsigned index;
    if (!account->closing) BarevSecurityUI_Update(account->security);
    if (!account->closing && BarevStream_TakePingReply(account->handle))
        purple_debug_info("voc-barev", "Ping: received peer response\n");
    for (index = 0; index < CONTACTS && !account->closing; ++index) {
        Contact *contact = &account->contacts[index];
        INT32 status;
        int security;
        CHAR fingerprint[72];
        CHAR text[BarevStanzas_maxStatusBytes+1];
        char *name, *message;
        if (!contact->jid) continue;
        security = BarevStream_ContactSecurity(account->handle, contact->index, fingerprint, sizeof(fingerprint));
        if (security != contact->security) {
            contact->security = security;
            purple_debug_info("voc-barev", "Peer %s security: %s\n", contact->jid, security_name(security));
        }
        status = BarevStream_ContactStatus(account->handle, contact->index, text, sizeof(text));
        if (status == contact->status && !g_strcmp0(contact->message, (char *)text)) continue;
        contact->status = status;
        g_free(contact->message); contact->message = g_strdup((char *)text);
        name = g_strdup(contact->jid);
        message = g_strdup(contact->message);
        if (status == BarevStanzas_offline) purple_prpl_got_user_status(account->purple, name, "offline", NULL);
        else purple_prpl_got_user_status(account->purple, name, status_id(status), "message", message, NULL);
        g_free(message); g_free(name);
    }
    while (!account->closing) {
        CHAR name[384], body[BarevStanzas_maxMessageBytes+1], markup[BarevStanzas_maxMarkupBytes+1];
        char *escaped;
        Contact *contact;
        if (!BarevStream_TakeFormattedMessage(account->handle, name, sizeof(name), body, sizeof(body), markup, sizeof(markup))) break;
        contact = find_contact(account, (char *)name);
        /* serv_got_im clears frontend typing. Apply the final coalesced chat
         * state after all queued message bodies have reached libpurple. */
        if (contact) contact->typing = BarevStanzas_stopped;
        escaped = *markup ? g_strdup((char *)markup) : purple_markup_escape_text((char *)body, -1);
        serv_got_im(purple_account_get_connection(account->purple), (char *)name,
            escaped, PURPLE_MESSAGE_RECV, time(NULL));
        g_free(escaped);
    }
    for (index = 0; index < CONTACTS && !account->closing; ++index) {
        Contact *contact = &account->contacts[index];
        INT32 typing;
        char *name;
        if (!contact->jid) continue;
        typing = BarevStream_ContactTyping(account->handle, contact->index);
        if (typing == contact->typing) continue;
        contact->typing = typing; name = g_strdup(contact->jid);
        if (typing == BarevStanzas_stopped)
            serv_got_typing_stopped(purple_account_get_connection(account->purple), name);
        else serv_got_typing(purple_account_get_connection(account->purple), name, 0,
            typing == BarevStanzas_composing ? PURPLE_TYPING : PURPLE_TYPED);
        g_free(name);
    }
    while (!account->closing) {
        CHAR name[384], bytes[BarevAvatar_maxBytes], hash[41];
        INT32 length;
        void *copy = NULL;
        if (!BarevStream_TakeAvatar(account->handle, name, sizeof(name), bytes, sizeof(bytes), hash, sizeof(hash), &length)) break;
        if (length) { copy = g_malloc(length); memcpy(copy, bytes, length); }
        purple_buddy_icons_set_for_user(account->purple, (char *)name, copy, length, length ? (char *)hash : NULL);
    }
    while (!account->closing) {
        INT32 notice = BarevStream_TakeAvatarNotice(account->handle);
        if (!notice) break;
        purple_debug_info("voc-barev", "Avatar: %s\n", avatar_notice(notice));
    }
    if (!account->closing) image_sync(account);
    if (!account->closing && account->transfers) {
        int32_t streams[CONNECTIONS];
        unsigned count = 0;
        GList *item;
        for (item = account->pipes; item && count < CONNECTIONS; item = item->next) {
            Pipe *pipe = item->data;
            if (pipe->handle && BarevStream_State(pipe->handle) == BarevStream_online) streams[count++] = pipe->handle;
        }
        for (index = 0; index < count && !account->closing; ++index)
            BarevTransfers_Offers(account->transfers, streams[index]);
        if (!account->closing) BarevTransfers_Sync(account->transfers);
    }
}

static void destroy_pipe(Pipe *pipe)
{
    Account *account = pipe->account;
    CHAR reason[96] = {0};
    if (pipe->handle) BarevStream_Reason(pipe->handle, reason, sizeof(reason));
    purple_debug_info("voc-barev", "Closing %s peer stream to %s%s%s: %s\n",
        pipe->incoming ? "incoming" : "outgoing", *pipe->remote ? pipe->remote : "unknown",
        pipe->expected && pipe->expected->jid ? " contact=" : "",
        pipe->expected && pipe->expected->jid ? pipe->expected->jid : "",
        *reason ? (char *)reason : "transport closed or account shutdown");
    remove_input(&pipe->read_watch);
    remove_input(&pipe->write_watch);
    if (pipe->tls) BarevTLS_Close(pipe->tls);
    else if (pipe->fd >= 0) BarevIO_Close(pipe->fd);
    if (pipe->handle) BarevStream_Lost(pipe->handle);
    BarevNetwork_DropSocket(pipe->policy);
    account->pipes = g_list_remove(account->pipes, pipe);
    --pipe_count;
    g_free(pipe);
    if (!account->closing) BarevSecurityUI_Update(account->security);
}

static void reconcile(Account *account)
{
    GList *item = account->pipes;
    while (item) {
        Pipe *pipe = item->data;
        item = item->next;
        if (pipe->handle && BarevStream_State(pipe->handle) < 0) {
            destroy_pipe(pipe);
        }
    }
}

static void io_ready(gpointer data, gint fd, PurpleInputCondition condition);

static void tls_failure(Pipe *pipe, const char *phase, const CHAR *error)
{
    purple_debug_warning("voc-barev", "TLS %s failed for %s peer [%s]:%d%s%s (account=%s): %s\n",
        phase, pipe->incoming ? "incoming" : "outgoing",
        *pipe->remote ? pipe->remote : "unknown", pipe->remote_port,
        pipe->expected && pipe->expected->jid ? " contact=" : "",
        pipe->expected && pipe->expected->jid ? pipe->expected->jid : "",
        purple_account_get_username(pipe->account->purple), (const char *)error);
}

static gboolean tls_progress(Pipe *pipe)
{
    CHAR pin[32], error[128];
    INT32 result;
    if (!pipe->tls && BarevStream_TLSKey(pipe->handle, pin, sizeof(pin))) {
        int fd = BarevIO_Release(pipe->fd);
        if (fd < 0) return FALSE;
        pipe->tls = BarevTLS_Begin(fd, (BOOLEAN)(pipe->incoming != FALSE),
            &pipe->account->identity, BarevIdentity_Key__typ, pin, sizeof(pin), 32);
        if (!pipe->tls) {
            BarevTLS_Error(0, error, sizeof(error));
            tls_failure(pipe, "initialization", error);
            pipe->fd = -1; return FALSE;
        }
    }
    if (!pipe->tls || BarevTLS_Authenticated(pipe->tls)) return TRUE;
    result = BarevTLS_Poll(pipe->tls);
    if (result < 0) {
        BarevTLS_Error(pipe->tls, error, sizeof(error));
        tls_failure(pipe, "authentication", error);
        return FALSE;
    }
    return result == 0 || BarevStream_Secured(pipe->handle, TRUE);
}

static gboolean flush(Pipe *pipe)
{
    CHAR bytes[4096];
    unsigned budget = 16384;
    int32_t length;
    gboolean blocked = FALSE, want_write;
    if (!tls_progress(pipe)) return FALSE;
    if (pipe->tls && !BarevTLS_Authenticated(pipe->tls)) goto watches;
    while (budget && (length = BarevStream_Peek(pipe->handle, bytes, sizeof(bytes))) > 0) {
        if ((unsigned)length > budget) length = (INT32)budget;
        INT32 sent = pipe->tls ? BarevTLS_Write(pipe->tls, bytes, sizeof(bytes), length)
            : BarevIO_Write(pipe->fd, bytes, sizeof(bytes), length);
        if (!pipe->tls && BarevIO_Interrupted(sent)) continue;
        if (pipe->tls ? sent == BarevTLS_wouldBlock : BarevIO_WouldBlock(sent)) { blocked = TRUE; break; }
        if (sent <= 0) return FALSE;
        BarevStream_Sent(pipe->handle, sent);
        budget -= (unsigned)sent;
        if (!tls_progress(pipe)) return FALSE;
        if (pipe->tls && !BarevTLS_Authenticated(pipe->tls)) break;
    }
watches:
    length = BarevStream_Peek(pipe->handle, bytes, sizeof(bytes));
    want_write = pipe->tls && BarevTLS_WantsWrite(pipe->tls);
    if (length && (!pipe->tls || (BarevTLS_Authenticated(pipe->tls) && !blocked))) want_write = TRUE;
    if (want_write && !pipe->write_watch) {
        pipe->write_watch = purple_input_add(pipe->fd, PURPLE_INPUT_WRITE, io_ready, pipe);
        if (!pipe->write_watch) return FALSE;
    } else if (!want_write && pipe->write_watch) {
        remove_input(&pipe->write_watch);
    }
    return BarevStream_State(pipe->handle) >= 0;
}

static gboolean receive_pipe(Pipe *pipe)
{
    unsigned budget = 16384;
    if (pipe->tls && !BarevTLS_Authenticated(pipe->tls)) return TRUE;
    while (budget) {
        CHAR bytes[4096];
        INT32 maximum = BarevStream_ReadLimit(pipe->handle);
        if ((unsigned)maximum > budget) maximum = (INT32)budget;
        INT32 length = pipe->tls ? BarevTLS_Read(pipe->tls, bytes, sizeof(bytes), maximum)
            : BarevIO_Read(pipe->fd, bytes, sizeof(bytes), maximum);
        if (!pipe->tls && BarevIO_Interrupted(length)) continue;
        if (pipe->tls ? length == BarevTLS_wouldBlock : BarevIO_WouldBlock(length)) break;
        if (length <= 0) {
            if (length == 0) purple_debug_info("voc-barev", "Peer socket reached EOF\n");
            else purple_debug_info("voc-barev", "Peer socket read failed (code %d)\n", length);
            return FALSE;
        }
        if (!BarevNetwork_Receive(pipe->policy, native_now(), length)) {
            purple_debug_info("voc-barev", "Peer socket receive-rate limit exceeded\n");
            return FALSE;
        }
        if (BarevStream_Feed(pipe->handle, bytes, length, length) < 0) return FALSE;
        budget -= (unsigned)length;
        if (!flush(pipe)) return FALSE;
        if (pipe->tls && !BarevTLS_Authenticated(pipe->tls)) break;
    }
    return TRUE;
}

static gboolean established(Pipe *pipe)
{
    char peer[INET6_ADDRSTRLEN], local[INET6_ADDRSTRLEN];
    if (!endpoints(pipe, peer, local)) return FALSE;
    g_strlcpy(pipe->remote, peer, sizeof(pipe->remote));
    pipe->handle = BarevStream_NewConnection(pipe->account->handle,
        pipe->expected ? pipe->expected->index : 0, (BOOLEAN)(pipe->incoming != FALSE),
        (CHAR *)peer, strlen(peer)+1, (CHAR *)local, strlen(local)+1);
    if (!pipe->handle) return FALSE;
    if (!BarevStream_AttachSocket(pipe->handle, pipe->policy)) return FALSE;
    pipe->connecting = FALSE;
    pipe->read_watch = purple_input_add(pipe->fd, PURPLE_INPUT_READ, io_ready, pipe);
    return pipe->read_watch && flush(pipe);
}

static void io_ready(gpointer data, gint fd, PurpleInputCondition condition)
{
    Pipe *pipe = data;
    Account *account = pipe->account;
    HostFrame frame;
    gboolean okay = TRUE;
    (void)fd;
    account_ref(account);
    if (account->closing || !enter(&frame)) { account_unref(account); return; }
    if (BarevNetwork_Expired(pipe->policy, native_now())) okay = FALSE;
    else if (pipe->connecting) {
        INT32 error = BarevIO_ConnectError(pipe->fd);
        if (!BarevIO_IsPending(error)) {
            remove_input(&pipe->write_watch);
            okay = error == 0;
            if (okay) okay = established(pipe);
        }
    } else {
        okay = flush(pipe);
        if (okay && ((condition & PURPLE_INPUT_READ) || (pipe->tls && BarevTLS_Pending(pipe->tls))))
            okay = receive_pipe(pipe);
        if (okay) okay = flush(pipe);
    }
    if (!okay) destroy_pipe(pipe);
    reconcile(account);
    sync_contacts(account);
    leave(&frame);
    account_unref(account);
}

static Pipe *new_pipe(Account *account, int fd, Contact *expected, gboolean incoming)
{
    Pipe *pipe;
    int32_t policy = BarevNetwork_NewSocket(account->handle, expected ? expected->index : 0, native_now());
    if (!policy) { BarevIO_Close(fd); return NULL; }
    pipe = g_new0(Pipe, 1);
    pipe->account = account; pipe->fd = fd; pipe->expected = expected; pipe->incoming = incoming;
    pipe->policy = policy;
    account->pipes = g_list_prepend(account->pipes, pipe);
    ++pipe_count;
    return pipe;
}

static void accept_ready(gpointer data, gint fd, PurpleInputCondition condition)
{
    Account *account = data;
    HostFrame frame;
    unsigned count;
    (void)condition;
    account_ref(account);
    if (account->closing || !enter(&frame)) { account_unref(account); return; }
    for (count = 0; count < 8; ++count) {
        int accepted = BarevIO_Accept(fd);
        Pipe *pipe;
        if (accepted < 0) break;
        pipe = new_pipe(account, accepted, NULL, TRUE);
        if (pipe && !established(pipe)) destroy_pipe(pipe);
    }
    reconcile(account);
    sync_contacts(account);
    leave(&frame);
    account_unref(account);
}

static void dial(Account *account, int32_t index)
{
    CHAR ip[16];
    Contact *contact = NULL;
    unsigned i;
    int fd, port = BarevNetwork_Destination(account->handle, index, ip, sizeof(ip));
    Pipe *pipe;
    if (!port) return;
    for (i = 0; i < CONTACTS; ++i)
        if (account->contacts[i].jid && account->contacts[i].index == index) { contact = &account->contacts[i]; break; }
    if (!contact) return;
#ifdef BAREV_PROTOCOL_TEST
    if (*fixture_local) memcpy(ip, &in6addr_loopback, sizeof(ip));
#endif
    fd = BarevIO_Connect((CHAR *)&account->native, sizeof(account->native), ip, sizeof(ip), port);
    if (fd < 0) return;
    pipe = new_pipe(account, fd, contact, FALSE);
    if (!pipe) return;
    if (!BarevIO_Pending(fd)) {
        if (!established(pipe)) destroy_pipe(pipe);
    } else {
        pipe->connecting = TRUE;
        pipe->write_watch = purple_input_add(fd, PURPLE_INPUT_WRITE, io_ready, pipe);
        if (!pipe->write_watch) destroy_pipe(pipe);
    }
}

static gboolean step(gpointer data)
{
    Account *account = data;
    HostFrame frame;
    GList *item;
    int32_t index;
    gint64 now = native_now();
    account_ref(account);
    if (account->closing || !enter(&frame)) { account_unref(account); return FALSE; }
    {
        int32_t elapsed = BarevNetwork_Advance(account->handle, now);
        while (elapsed-- > 0) BarevStream_Tick(account->handle);
    }
    item = account->pipes;
    while (item) {
        Pipe *pipe = item->data;
        item = item->next;
        if (BarevNetwork_Expired(pipe->policy, now))
            destroy_pipe(pipe);
        else if (!pipe->connecting && (!flush(pipe) ||
            (pipe->tls && BarevTLS_Pending(pipe->tls) && !receive_pipe(pipe)))) destroy_pipe(pipe);
    }
    reconcile(account);
    while (!account->closing && (index = BarevNetwork_NextDial(account->handle, now)) > 0) dial(account, index);
    sync_contacts(account);
    leave(&frame);
    {
        gboolean keep = !account->closing;
        account_unref(account);
        return keep;
    }
}

static gboolean timer(gpointer data)
{
    Account *account = data;
    gboolean keep;
    account_ref(account);
    keep = step(account);
    if (account->closing && account->timer) {
        account->timer = 0;
        accounts = g_list_remove(accounts, account);
        account_unref(account);
    }
    account_unref(account);
    return keep;
}

static Contact *find_contact(Account *account, const char *name)
{
    unsigned index;
    for (index = 0; index < CONTACTS; ++index)
        if (account->contacts[index].jid && !strcmp(account->contacts[index].jid, name)) return &account->contacts[index];
    return NULL;
}

static gboolean transfer_peer(gpointer data, const char *who, int32_t *stream, int32_t *index, struct in6_addr *peer)
{
    Account *account = data;
    Contact *contact;
    char name[384];
    if (account->closing || !canonical(who, name) || !(contact = find_contact(account, name))) return FALSE;
    *stream = BarevStream_ContactConnection(account->handle, contact->index);
    *index = contact->index;
    return *stream && BarevNetwork_Destination(account->handle, contact->index, (CHAR *)peer, sizeof(*peer)) != 0;
}

static void transfer_flush(gpointer data)
{
    Account *account = data;
    GList *item = account->pipes;
    while (item && !account->closing) {
        Pipe *pipe = item->data;
        item = item->next;
        if (!pipe->connecting && !flush(pipe)) destroy_pipe(pipe);
    }
}

static BarevImages_Context image_context(Account *account, const char *who)
{
    char name[384];
    Contact *contact;
    if (account->closing || !canonical(who, name) || !(contact = find_contact(account, name))) return NULL;
    return BarevStream_ImageContext(account->handle, contact->index);
}

static int image_send(gpointer owner, const char *who, const guchar *bytes, size_t length, const char *filename)
{
    Account *account = owner;
    HostFrame frame;
    BarevImages_Context context;
    Contact *contact;
    char name[384];
    int token = 0;
    if (length > BarevImages_maxImageBytes || !enter(&frame)) return 0;
    account_ref(account);
    if (!account->closing && canonical(who, name) && (contact = find_contact(account, name)) &&
        BarevStream_ContactOnline(account->handle, contact->index) && (context = image_context(account, name))) {
        token = BarevImages_Send(context, (CHAR *)bytes, length, length, (CHAR *)filename, strlen(filename)+1);
        purple_debug_info("voc-barev", "Image submission to %s: %zu bytes, token=%d (%s)\n",
            name, length, token, token ? "queued, delivery pending" : "rejected");
        if (token) transfer_flush(account);
    } else if (!account->closing) {
        purple_debug_warning("voc-barev", "Image submission rejected for %s: no online image context\n", who);
    }
    leave(&frame); account_unref(account); return token;
}

static gboolean image_accept(gpointer owner, const char *who, int token, gboolean accepted)
{
    Account *account = owner;
    HostFrame frame;
    BarevImages_Context context;
    gboolean okay = FALSE;
    if (!enter(&frame)) return FALSE;
    account_ref(account);
    context = image_context(account, who);
    if (context) {
        okay = BarevImages_Accept(context, token, accepted);
        transfer_flush(account);
        if (!account->closing) image_sync(account);
    }
    leave(&frame); account_unref(account); return okay;
}

static void image_cancel(gpointer owner, const char *who, int token)
{
    Account *account = owner;
    HostFrame frame;
    BarevImages_Context context;
    if (!enter(&frame)) return;
    account_ref(account); context = image_context(account, who);
    if (context) { BarevImages_Cancel(context, token); transfer_flush(account); }
    leave(&frame); account_unref(account);
}

static int image_progress(gpointer owner, const char *who, int token)
{
    Account *account = owner;
    HostFrame frame;
    BarevImages_Context context;
    int done = -1;
    if (!enter(&frame)) return -1;
    context = image_context(account, who); if (context) done = BarevImages_Progress(context, token);
    leave(&frame); return done;
}

static const char *image_event_name(int kind)
{
    switch (kind) {
    case BarevImages_offer: return "awaiting receiver consent";
    case BarevImages_received: return "received";
    case BarevImages_sent: return "peer acknowledged transfer";
    case BarevImages_failed: return "failed or declined";
    case 5: return "sending IBB image";
    default: return "unknown";
    }
}

static void image_sync(Account *account)
{
    unsigned index, budget = 32;
    for (index = 0; index < CONTACTS && !account->closing && budget; ++index) {
        Contact *contact = &account->contacts[index];
        BarevImages_Context context;
        if (!contact->jid) continue;
        context = BarevStream_ImageContext(account->handle, contact->index);
        while (context && context->event && !account->closing && budget) {
            --budget;
            BarevImages_Event event = context->event;
            int token = event->token, kind = event->kind;
            size_t size = event->size;
            char *who = g_strdup(contact->jid), *name = g_strdup((char *)event->name->data), *caption = g_strdup((char *)event->caption->data);
            guchar *bytes = NULL;
            INT32 length = 0;
            if (kind == BarevImages_received && size && size <= BarevImages_maxImageBytes) {
                bytes = g_malloc(size); length = BarevImages_ReadEvent(context, bytes, size);
            }
            BarevImages_DropEvent(context);
            purple_debug_info("voc-barev", "Image event for %s: token=%d %s bytes=%zu\n",
                who, token, image_event_name(kind), size);
            BarevImageUI_Event(account->images, who, token, kind, size, name, caption, bytes, length);
            g_free(who); g_free(name); g_free(caption); g_free(bytes);
        }
    }
    if (!account->closing) BarevImageUI_Update(account->images);
}

static void file_preview(gpointer owner, PurpleXfer *xfer)
{
    Account *account = owner;
    account_ref(account);
    if (!account->closing) BarevImageUI_FileCompleted(account->images, xfer);
    account_unref(account);
}

/* A NULL result means the contact is enabled, including an existing contact. */
static const char *add_contact(Account *account, PurpleBuddy *buddy)
{
    char name[384], own[384];
    unsigned index;
    int port;
    int32_t handle;
    Contact *contact;
    PurpleBuddyIcon *icon;
    if (!canonical(purple_buddy_get_name(buddy), name))
        return "The username must be nick@Yggdrasil-IPv6 or nick@<encoded>.barev.v6.alt. Check for extra spaces or invisible characters.";
    if (find_contact(account, name)) return NULL;
    g_snprintf(own, sizeof(own), "%s@%s", purple_account_get_username(account->purple), account->address);
    if (!strcmp(name, own)) return "This is your own Barev address. Add the other person's address instead.";
    port = purple_blist_node_get_int(PURPLE_BLIST_NODE(buddy), "barev_port");
    if (!port) port = purple_account_get_int(account->purple, "peer_port", DEFAULT_PORT);
    if (!BarevAddress_Port(port)) return "The contact's port must be between 1 and 65535. Check the account's default peer port and any saved contact port.";
    for (index = 0; index < CONTACTS; ++index) if (!account->contacts[index].jid) break;
    if (index == CONTACTS) return "This account already has the maximum of 128 enabled contacts. Remove a contact before adding another.";
    handle = BarevStream_AddContact(account->handle, (CHAR *)name, strlen(name)+1);
    if (!handle) return "The protocol runtime could not register this contact. Reconnect the account and try again.";
    if (!BarevNetwork_SetPort(account->handle, handle, port)) {
        BarevStream_RemoveContact(account->handle, handle);
        return "The protocol runtime could not configure this contact's port. Reconnect the account and try again.";
    }
    contact = &account->contacts[index];
    contact->jid = g_strdup(name); contact->index = handle; contact->status = BarevStanzas_offline;
    contact->typing = BarevStanzas_stopped;
    contact->message = g_strdup("");
    icon = purple_buddy_icons_find(account->purple, purple_buddy_get_name(buddy));
    if (icon) {
        size_t length;
        gconstpointer bytes = purple_buddy_icon_get_data(icon, &length);
        if (!account->closing && bytes && length <= BarevAvatar_maxBytes) {
            gboolean okay = BarevStream_RestoreAvatar(account->handle, handle, (CHAR *)bytes, length, length);
            purple_debug_info("voc-barev", "Peer avatar cache: %s\n", okay ? "validated" : "ignored unsupported image");
        }
        purple_buddy_icon_unref(icon);
    }
    return NULL;
}

static gboolean save_status(Account *account, PurpleStatus *status)
{
    PurpleStatusPrimitive primitive;
    const char *message;
    char *plain = NULL;
    INT32 mode;
    gboolean okay;
    if (!status || !purple_status_is_online(status)) return TRUE;
    primitive = purple_status_type_get_primitive(purple_status_get_type(status));
    switch (primitive) {
    case PURPLE_STATUS_AWAY: mode = BarevStanzas_away; break;
    case PURPLE_STATUS_UNAVAILABLE: mode = BarevStanzas_dnd; break;
    case PURPLE_STATUS_EXTENDED_AWAY: mode = BarevStanzas_extendedAway; break;
    default: mode = BarevStanzas_available; break;
    }
    message = purple_status_get_attr_string(status, "message");
    if (!message) message = "";
    if (strnlen(message, 65537) > 65536 || !g_utf8_validate(message, -1, NULL)) return FALSE;
    purple_markup_html_to_xhtml(message, NULL, &plain);
    okay = plain && BarevStream_SetStatus(account->handle, mode, (CHAR *)plain, strlen(plain)+1);
    g_free(plain);
    return okay;
}

static gboolean save_avatar(Account *account, PurpleStoredImage *image)
{
    const void *bytes = image ? purple_imgstore_get_data(image) : "";
    size_t length = image ? purple_imgstore_get_size(image) : 0;
    if (length > BarevAvatar_maxBytes || (!bytes && length)) return FALSE;
    return BarevStream_SetAvatar(account->handle, (CHAR *)(bytes ? bytes : ""), length, length) != 0;
}

/* Only explicitly configured local icon paths reach this native file boundary.
 * Image data from peer stanzas never supplies a filename. */
static gpointer read_icon(const char *path, size_t *length)
{
    struct stat info;
    guchar *bytes;
    size_t at = 0;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    *length = 0;
    if (fd < 0) return NULL;
    if (fstat(fd, &info) || !S_ISREG(info.st_mode) || info.st_size <= 0 || info.st_size > BarevAvatar_maxBytes) {
        close(fd); return NULL;
    }
    bytes = g_malloc((size_t)info.st_size);
    while (at < (size_t)info.st_size) {
        ssize_t count = read(fd, bytes+at, (size_t)info.st_size-at);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { g_free(bytes); close(fd); return NULL; }
        at += (size_t)count;
    }
    close(fd); *length = at; return bytes;
}

static void load_avatar(Account *account, PurpleConnection *gc)
{
    PurpleStoredImage *image = purple_buddy_icons_find_account_icon(account->purple);
    const char *path = NULL;
    gpointer bytes = NULL;
    size_t length = 0;
    if (image) {
        gboolean okay = save_avatar(account, image);
        purple_debug_info("voc-barev", "Startup cached avatar: %s\n", okay ? "loaded" : "unsupported image or limits");
        purple_imgstore_unref(image);
        return;
    }
    if (purple_account_get_bool(account->purple, "use-global-buddyicon", TRUE) &&
        !g_strcmp0(purple_core_get_ui(), "gtk-gaim") && purple_prefs_exists("/pidgin/accounts/buddyicon"))
        path = purple_prefs_get_path("/pidgin/accounts/buddyicon");
    if (!path || !*path) path = purple_account_get_buddy_icon_path(account->purple);
    if (!path || !*path) {
        purple_debug_info("voc-barev", "Startup avatar: none configured\n");
        return;
    }
    if (!g_strcmp0(purple_core_get_ui(), "gtk-gaim")) {
        GModule *host = g_module_open(NULL, G_MODULE_BIND_LAZY);
        gpointer symbol;
        gpointer (*convert)(PurplePlugin *, const char *, size_t *) = NULL;
        if (host && g_module_symbol(host, "pidgin_convert_buddy_icon", &symbol))
            memcpy(&convert, &symbol, sizeof(convert));
        /* Pidgin owns local image decoding, resizing and format conversion.
         * Its returned GLib allocation is copied into the Oberon state. */
        if (convert) bytes = convert(purple_connection_get_prpl(gc), path, &length);
        else bytes = read_icon(path, &length);
        if (host) g_module_close(host);
    } else bytes = read_icon(path, &length);
    if (bytes && length <= BarevAvatar_maxBytes &&
        BarevStream_SetAvatar(account->handle, bytes, length, length))
        purple_debug_info("voc-barev", "Startup configured avatar: loaded\n");
    else purple_debug_warning("voc-barev", "Startup configured avatar: unreadable, unsupported image or limits\n");
    g_free(bytes);
}

static void login(PurpleAccount *purple);

static gboolean profile_busy(const char *profile)
{
#ifdef BAREV_PROTOCOL_TEST
    if (fixture_profile_hold) return TRUE;
#endif
    return BarevPostIO_ProfileBusy(profile) != 0;
}

static gboolean profile_ready(gpointer data)
{
    Account *account = data;
    gboolean keep = TRUE;
    if (depth || g_thread_self() != owner_thread) return TRUE;
    account_ref(account);
    if (account->closing) {
        account->timer = 0; accounts = g_list_remove(accounts, account); account_unref(account); keep = FALSE;
    } else {
        const char *ui = purple_core_get_ui();
        char *profile = ui && strstr(ui, "haze") ? g_build_filename(g_get_home_dir(), ".purple", NULL) : g_strdup(purple_user_dir());
        gboolean busy = profile_busy(profile);
        g_free(profile);
        if (!busy || g_get_monotonic_time()-account->waiting_since >= 10000000) {
            PurpleAccount *purple = account->purple;
            PurpleConnection *gc = purple_account_get_connection(purple);
            account->timer = 0; account->closing = TRUE;
            accounts = g_list_remove(accounts, account);
            if (gc && purple_connection_get_protocol_data(gc) == account) purple_connection_set_protocol_data(gc, NULL);
            account_unref(account); keep = FALSE;
            if (gc) {
                if (!busy) login(purple);
                else purple_connection_error_reason(gc, PURPLE_CONNECTION_ERROR_NETWORK_ERROR,
                    "Barev profile storage is still busy. Retry after the checkpoint operation finishes.");
            }
        }
    }
    account_unref(account); return keep;
}

static void login(PurpleAccount *purple)
{
    PurpleConnection *gc = purple_account_get_connection(purple);
    HostFrame frame;
    Account *account;
    CHAR local_ip[16];
    INT64 local_scope;
    INT32 local_port;
    GSList *buddies, *item;
    const char *nick = purple_account_get_username(purple);
    char *identity_profile;
    const char *ui;
    INT32 identity_result;
    CHAR identity_id[65];
    {
        const char *name = purple_core_get_ui();
        char *profile = name && strstr(name, "haze") ? g_build_filename(g_get_home_dir(), ".purple", NULL) : g_strdup(purple_user_dir());
        gboolean busy = profile_busy(profile);
        g_free(profile);
        if (busy) {
            account = g_new0(Account, 1); account->purple = purple; account->refs = 1; account->listener = -1;
            account->waiting_profile = TRUE; account->waiting_since = g_get_monotonic_time();
            account->timer = purple_timeout_add(25, profile_ready, account);
            if (!account->timer) {
                account_unref(account);
                purple_connection_error_reason(gc, PURPLE_CONNECTION_ERROR_NETWORK_ERROR, "Cannot schedule Barev profile initialization.");
                return;
            }
            accounts = g_list_prepend(accounts, account); purple_connection_set_protocol_data(gc, account); return;
        }
    }
    if (!enter(&frame)) return;
    purple_debug_info("voc-barev", "Starting VOC Barev %s\n", BAREV_VERSION);
    account = g_new0(Account, 1);
    account->purple = purple; account->listener = -1; account->refs = 1;
    account->port = purple_account_get_int(purple, "port", DEFAULT_PORT);
    if (!nick || !g_utf8_validate(nick, -1, NULL) || strlen(nick) > 256 ||
        !local_address(purple, account->address, &account->native)) goto bad_address;
    account->handle = BarevStream_NewAccount((CHAR *)nick, strlen(nick)+1,
        (CHAR *)account->address, strlen(account->address)+1);
    if (!account->handle) goto bad_address;
    ui = purple_core_get_ui();
    /* Haze can discard its active libpurple profile between sessions. */
    identity_profile = ui && strstr(ui, "haze")
        ? g_build_filename(g_get_home_dir(), ".purple", NULL) : g_strdup(purple_user_dir());
    {
        const char *expected = purple_account_get_string(purple, "barev_identity", "");
        identity_result = BarevIdentity_Open((CHAR *)identity_profile, strlen(identity_profile)+1,
            (CHAR *)nick, strlen(nick)+1, (CHAR *)expected, strlen(expected)+1,
            &account->identity, BarevIdentity_Key__typ);
    }
    if (identity_result || !BarevIdentity_IdentifierOf(&account->identity, BarevIdentity_Key__typ,
            identity_id, sizeof(identity_id))) { g_free(identity_profile); goto bad_identity; }
    if (!BarevStream_ConfigurePins(account->handle, (CHAR *)identity_profile, strlen(identity_profile)+1,
            identity_id, sizeof(identity_id))) { g_free(identity_profile); goto bad_identity; }
    account->identity_profile = identity_profile;
    purple_account_set_string(purple, "barev_identity", (char *)identity_id);
    g_strlcpy(account->identity_id, (char *)identity_id, sizeof(account->identity_id));
    gc->flags |= PURPLE_CONNECTION_HTML;
    gc->flags &= ~PURPLE_CONNECTION_NO_IMAGES;
    BarevStream_ConfigureImages(account->handle,
        CLAMP(purple_account_get_int(purple, "image_auto_kib", 256), 0, 16384)*1024,
        CLAMP(purple_account_get_int(purple, "image_bob_kib", 64), 1, 256)*1024);
    (void)BarevNetwork_Advance(account->handle, native_now());
    if (!save_status(account, purple_presence_get_active_status(purple_account_get_presence(purple)))) goto bad_status;
    load_avatar(account, gc);
    if (!BarevAddress_Port(account->port)) {
#ifdef BAREV_PROTOCOL_TEST
        if (!*fixture_local || account->port != 0)
#endif
        goto bad_listener;
    }
    account->listener = BarevIO_Listen((CHAR *)&account->native, sizeof(account->native), account->port, 16);
    if (account->listener < 0) goto bad_listener;
    if (!BarevIO_Local(account->listener, local_ip, sizeof(local_ip), &local_scope, &local_port)) goto bad_listener;
    account->port = local_port;
    account->listener_watch = purple_input_add(account->listener, PURPLE_INPUT_READ, accept_ready, account);
    account->timer = purple_timeout_add(1000, timer, account);
    if (!account->listener_watch || !account->timer) goto bad_listener;
    account->transfers = BarevTransfers_New(purple, account->handle, &account->native, account->address,
#ifdef BAREV_PROTOCOL_TEST
        *fixture_local != 0,
#else
        FALSE,
#endif
        transfer_peer, transfer_flush, account);
    accounts = g_list_prepend(accounts, account);
    purple_connection_set_protocol_data(gc, account);
    account->security = BarevSecurityUI_New(purple, security_describe, account);
    purple_debug_info("voc-barev", "Pidgin security indicator: %s\n",
        account->security ? "available" : "unavailable in this frontend or build");
    {
        BarevImageBackend backend = {account, image_send, image_accept, image_cancel, image_progress};
        account->images = BarevImageUI_New(purple, &backend);
    }
    BarevTransfers_SetPreview(account->transfers, file_preview);
    account_ref(account);
    buddies = purple_find_buddies(purple, NULL);
    for (item = buddies; item && !account->closing; item = item->next) add_contact(account, item->data);
    g_slist_free(buddies);
    if (!account->closing) {
        account->listed = TRUE;
        purple_connection_set_state(gc, PURPLE_CONNECTED);
        if (!account->closing) BarevDBus_AccountsChanged(dbus_service);
    }
    if (!account->closing) step(account);
    account_unref(account);
    leave(&frame);
    return;
bad_address:
    purple_connection_error_reason(gc, PURPLE_CONNECTION_ERROR_INVALID_SETTINGS,
        "Use a UTF-8 nickname and an assigned Yggdrasil IPv6 address. Set Local IPv6 explicitly if several are available.");
    goto failed;
bad_identity:
    purple_debug_error("voc-barev", "Identity initialization failed (code %d).\n", identity_result);
    purple_connection_error_reason(gc, PURPLE_CONNECTION_ERROR_INVALID_SETTINGS,
        "Cannot load the Barev identity. Check the profile's barev directory, private permissions and account identity setting. Restore missing keys from backup; do not delete the identity to fix a login error.");
    goto failed;
bad_status:
    purple_connection_error_reason(gc, PURPLE_CONNECTION_ERROR_INVALID_SETTINGS,
        "Status text must be valid UTF-8 of at most 1024 bytes.");
    goto failed;
bad_listener:
    purple_connection_error_reason(gc, PURPLE_CONNECTION_ERROR_NETWORK_ERROR,
        "Cannot listen on the selected Yggdrasil IPv6 address and port.");
failed:
    BarevIdentity_Clear(&account->identity, BarevIdentity_Key__typ);
    remove_input(&account->listener_watch);
    if (account->listener >= 0) BarevIO_Close(account->listener);
    if (account->handle) BarevStream_FreeAccount(account->handle);
    retire_account(account);
    leave(&frame);
}

static void disconnect(PurpleConnection *gc)
{
    Account *account = purple_connection_get_protocol_data(gc);
    HostFrame frame;
    unsigned index;
    if (!account || !enter(&frame)) return;
    account->closing = TRUE;
    account->listed = FALSE;
    publishing_close(account);
    if (account->waiting_profile) {
        purple_connection_set_protocol_data(gc, NULL); leave(&frame); retire_account(account); return;
    }
    BarevDBus_AccountsChanged(dbus_service);
    {
        BarevSecurityUI *security = account->security;
        account->security = NULL; BarevSecurityUI_Close(security);
    }
    {
        BarevPinUI *pins = account->pins;
        account->pins = NULL; BarevPinUI_Close(pins);
    }
    BarevIdentity_Clear(&account->identity, BarevIdentity_Key__typ);
    purple_connection_set_protocol_data(gc, NULL);
    {
        BarevImageUI *images = account->images;
        account->images = NULL; BarevImageUI_Close(images);
    }
    {
        BarevTransfers *transfers = account->transfers;
        account->transfers = NULL;
        BarevTransfers_Close(transfers);
    }
    remove_input(&account->listener_watch);
    if (account->listener >= 0) BarevIO_Close(account->listener);
    while (account->pipes) {
        Pipe *pipe = account->pipes->data;
        if (!pipe->connecting) {
            static CHAR ending[] = "</stream:stream>";
            (void)BarevIO_Write(pipe->fd, ending, sizeof(ending), sizeof(ending)-1);
        }
        destroy_pipe(pipe);
    }
    BarevStream_FreeAccount(account->handle);
    for (index = 0; index < CONTACTS; ++index) {
        Contact *contact = &account->contacts[index];
        contact->status = BarevStanzas_offline;
        if (contact->jid && contact->typing != BarevStanzas_stopped) {
            char *name = g_strdup(contact->jid);
            contact->typing = BarevStanzas_stopped;
            serv_got_typing_stopped(gc, name);
            g_free(name);
        }
    }
    leave(&frame);
    retire_account(account);
}

static const char *normalize(const PurpleAccount *account, const char *name)
{
    static char output[384];
    HostFrame frame;
    gboolean okay;
    if (!enter(&frame)) return NULL;
    okay = canonical(name, output);
    if (!okay && account && name && strlen(name) <= 256 &&
        !strcmp(name, purple_account_get_username(account)) && g_utf8_validate(name, -1, NULL) &&
        BarevAddress_Nick((CHAR *)name, strlen(name)+1)) {
        g_strlcpy(output, name, sizeof(output));
        okay = TRUE;
    }
    leave(&frame);
    return okay ? output : NULL;
}

static void add_buddy(PurpleConnection *gc, PurpleBuddy *buddy, PurpleGroup *group)
{
    Account *account = purple_connection_get_protocol_data(gc);
    HostFrame frame;
    const char *error;
    (void)group;
    if (!account || !enter(&frame)) return;
    account_ref(account);
    error = add_contact(account, buddy);
    if (error) {
        purple_debug_warning("voc-barev", "Contact add rejected: %s\n", error);
        /* Pidgin inserts the local buddy before invoking the protocol callback. */
        purple_blist_remove_buddy(buddy);
        if (!account->closing) purple_notify_error(gc, "VOC Barev contact", "Contact not added", error);
    }
    if (!account->closing) step(account);
    leave(&frame);
    account_unref(account);
}

static void remove_buddy(PurpleConnection *gc, PurpleBuddy *buddy, PurpleGroup *group)
{
    Account *account = purple_connection_get_protocol_data(gc);
    Contact *contact;
    HostFrame frame;
    GList *item;
    char name[384];
    gboolean typing;
    (void)group;
    if (!account || account->closing || !enter(&frame)) return;
    if (!canonical(purple_buddy_get_name(buddy), name) || !(contact = find_contact(account, name))) { leave(&frame); return; }
    account_ref(account);
    typing = contact->typing != BarevStanzas_stopped;
    contact->typing = BarevStanzas_stopped;
    item = account->pipes;
    while (item) {
        Pipe *pipe = item->data;
        item = item->next;
        if (pipe->expected == contact) destroy_pipe(pipe);
    }
    BarevImageUI_Forget(account->images, name);
    BarevStream_RemoveContact(account->handle, contact->index);
    g_clear_pointer(&contact->jid, g_free);
    g_clear_pointer(&contact->message, g_free);
    reconcile(account);
    if (!account->closing && account->transfers) BarevTransfers_Sync(account->transfers);
    if (typing && !account->closing) serv_got_typing_stopped(gc, name);
    leave(&frame);
    account_unref(account);
}

static GList *status_types(PurpleAccount *account)
{
    GList *types = NULL;
    (void)account;
    types = g_list_append(types, purple_status_type_new_with_attrs(PURPLE_STATUS_AVAILABLE, "available", "Available", TRUE, TRUE, FALSE,
        "message", "Message", purple_value_new(PURPLE_TYPE_STRING), NULL));
    types = g_list_append(types, purple_status_type_new_with_attrs(PURPLE_STATUS_AWAY, "away", "Away", TRUE, TRUE, FALSE,
        "message", "Message", purple_value_new(PURPLE_TYPE_STRING), NULL));
    types = g_list_append(types, purple_status_type_new_with_attrs(PURPLE_STATUS_UNAVAILABLE, "dnd", "Do Not Disturb", TRUE, TRUE, FALSE,
        "message", "Message", purple_value_new(PURPLE_TYPE_STRING), NULL));
    types = g_list_append(types, purple_status_type_new_with_attrs(PURPLE_STATUS_EXTENDED_AWAY, "xa", "Extended Away", TRUE, TRUE, FALSE,
        "message", "Message", purple_value_new(PURPLE_TYPE_STRING), NULL));
    return g_list_append(types, purple_status_type_new_full(PURPLE_STATUS_OFFLINE, "offline", "Offline", TRUE, TRUE, FALSE));
}
static const char *list_icon(PurpleAccount *account, PurpleBuddy *buddy)
{ (void)account; (void)buddy; return "voc-barev"; }
static int send_im(PurpleConnection *gc, const char *who, const char *text, PurpleMessageFlags flags)
{
    Account *account = purple_connection_get_protocol_data(gc);
    HostFrame frame;
    Contact *contact;
    char name[384], *plain = NULL, *xhtml = NULL, *without_images = NULL;
    GList *item;
    int result;
    INT32 connection;
    (void)flags;
    if (!account || account->closing || !enter(&frame)) return -ENOTCONN;
    account_ref(account);
    result = -EINVAL;
    if (!canonical(who, name) || !(contact = find_contact(account, name)) || !text) goto done;
    if (strnlen(text, 65537) > 65536) { result = -E2BIG; goto done; }
    if (!g_utf8_validate(text, -1, NULL)) goto done;
    result = BarevImageUI_Send(account->images, name, text, &without_images);
    /* The image adapter already explained a rejected selection. Zero suppresses
     * libpurple's generic send error and avoids logging an unsent image tag. */
    if (result == -EINVAL) { result = 0; goto done; }
    if (result < 0 || account->closing) goto done;
    result = -EINVAL;
    if (without_images) text = without_images;
    purple_markup_html_to_xhtml(text, &xhtml, &plain);
    if (!plain) goto done;
    if (without_images && !*g_strstrip(plain)) { result = 1; goto done; }
    connection = BarevStream_ContactConnection(account->handle, contact->index);
    result = BarevStream_SendFormattedMessage(account->handle, contact->index, (CHAR *)plain, strlen(plain)+1,
        (CHAR *)(xhtml ? xhtml : ""), xhtml ? strlen(xhtml)+1 : 1);
    if (result == BarevStream_invalidText) result = -E2BIG;
    else if (result == BarevStream_outputFull) {
        purple_debug_warning("voc-barev", "Outgoing message queue or stream buffer is full\n");
        result = -EAGAIN;
    }
    else if (result < 0) result = -ENOTCONN;
    else {
        gboolean queued = result == BarevStream_queued;
        if (queued) {
            PurpleConversation *conversation = purple_find_conversation_with_account(PURPLE_CONV_TYPE_IM, name, account->purple);
            purple_debug_info("voc-barev", "Message queued in memory until the contact connects\n");
            if (conversation) purple_conversation_write(conversation, NULL,
                "Message queued in memory; it will be sent when the contact connects. "
                "Disconnecting this account or quitting Pidgin discards pending messages.",
                PURPLE_MESSAGE_SYSTEM | PURPLE_MESSAGE_NO_LOG, time(NULL));
            result = 1;
        }
        item = account->pipes;
        while (item && !account->closing) {
            Pipe *pipe = item->data;
            item = item->next;
            if (connection && pipe->handle == connection && !flush(pipe)) {
                destroy_pipe(pipe);
                if (!queued) result = -EIO;
            }
        }
        if (!account->closing) {
            reconcile(account);
            sync_contacts(account);
        }
        if (queued && !account->closing) step(account);
    }
done:
    g_free(xhtml);
    g_free(plain);
    g_free(without_images);
    leave(&frame);
    account_unref(account);
    return result;
}

static void set_status(PurpleAccount *purple, PurpleStatus *status)
{
    PurpleConnection *gc = purple_account_get_connection(purple);
    Account *account = gc ? purple_connection_get_protocol_data(gc) : NULL;
    HostFrame frame;
    if (!account || account->closing || !enter(&frame)) return;
    account_ref(account);
    if (!save_status(account, status))
        purple_notify_error(gc, "VOC Barev status", "Status could not be sent",
            "Use valid UTF-8 text of at most 1024 bytes.");
    if (!account->closing) step(account);
    leave(&frame);
    account_unref(account);
}

static unsigned send_typing(PurpleConnection *gc, const char *who, PurpleTypingState state)
{
    Account *account = purple_connection_get_protocol_data(gc);
    HostFrame frame;
    Contact *contact;
    char name[384];
    INT32 mode, connection, result;
    unsigned refresh = 0;
    GList *item;
    if (!account || account->closing || !enter(&frame)) return 0;
    account_ref(account);
    if (!canonical(who, name) || !(contact = find_contact(account, name))) goto done;
    mode = state == PURPLE_TYPING ? BarevStanzas_composing : BarevStanzas_stopped;
    connection = BarevStream_ContactConnection(account->handle, contact->index);
    result = BarevStream_SendTyping(account->handle, contact->index, mode);
    if (result != BarevStream_online) goto done;
    refresh = mode == BarevStanzas_composing ? BarevStanzas_typingRefresh : 0;
    item = account->pipes;
    while (item) {
        Pipe *pipe = item->data;
        item = item->next;
        if (pipe->handle == connection && !flush(pipe)) { destroy_pipe(pipe); refresh = 0; }
    }
    reconcile(account); sync_contacts(account);
done:
    leave(&frame); account_unref(account);
    return refresh;
}

static void set_buddy_icon(PurpleConnection *gc, PurpleStoredImage *image)
{
    Account *account = purple_connection_get_protocol_data(gc);
    HostFrame frame;
    if (!account || account->closing || !enter(&frame)) return;
    account_ref(account);
    if (!save_avatar(account, image))
        purple_notify_error(gc, "VOC Barev avatar", "Avatar could not be sent",
            "Use a static PNG or JPEG up to 65535 bytes and 2048 by 2048 pixels.");
    if (!account->closing) step(account);
    leave(&frame); account_unref(account);
}

static PurpleXfer *new_xfer(PurpleConnection *gc, const char *who)
{
    Account *account = purple_connection_get_protocol_data(gc);
    PurpleXfer *xfer = NULL;
    HostFrame frame;
    if (!account || account->closing || !enter(&frame)) return NULL;
    account_ref(account);
    if (account->transfers) xfer = BarevTransfers_NewXfer(account->transfers, who);
    leave(&frame); account_unref(account); return xfer;
}

static void send_file(PurpleConnection *gc, const char *who, const char *path)
{
    PurpleXfer *xfer = new_xfer(gc, who);
    if (!xfer) return;
    if (path) purple_xfer_request_accepted(xfer, path);
    else purple_xfer_request(xfer);
}

static gboolean can_receive_file(PurpleConnection *gc, const char *who)
{
    Account *account = purple_connection_get_protocol_data(gc);
    HostFrame frame;
    struct in6_addr peer;
    int32_t stream, index;
    gboolean okay;
    if (!account || account->closing || !enter(&frame)) return FALSE;
    okay = transfer_peer(account, who, &stream, &index, &peer);
    leave(&frame); return okay;
}

static char *status_text(PurpleBuddy *buddy)
{
    PurpleStatus *status = purple_presence_get_active_status(purple_buddy_get_presence(buddy));
    const char *message = purple_status_get_attr_string(status, "message");
    return message && *message ? purple_markup_escape_text(message, -1) : NULL;
}

static void close_user_info(gpointer data)
{
    int id = GPOINTER_TO_INT(data);
    if (id) purple_imgstore_unref_by_id(id);
}

static void address_info(PurpleNotifyUserInfo *info, const char *who)
{
    HostFrame frame;
    CHAR ip[16], numeric[384], encoded[384], address[40];
    if (!who || !enter(&frame)) return;
    if (BarevAddress_Identity((CHAR *)who, strlen(who)+1, numeric, sizeof(numeric), ip) &&
        BarevAddress_EncodedIdentity(numeric, sizeof(numeric), encoded, sizeof(encoded)) &&
        BarevAddress_Format(ip, address, sizeof(address))) {
        purple_notify_user_info_add_pair_plaintext(info, "IPv6", (char *)address);
        purple_notify_user_info_add_pair_plaintext(info, "Barev address", (char *)encoded);
    }
    leave(&frame);
}

static void my_address(PurplePluginAction *action)
{
    PurpleConnection *gc = action->context;
    Account *account = purple_connection_get_protocol_data(gc);
    PurpleNotifyUserInfo *info;
    char *jid;
    CHAR identifier[65], fingerprint[72], payload[1025];
    int qr_id = 0;
    HostFrame frame;
    if (!account || account->closing) return;
    jid = g_strdup_printf("%s@%s", purple_account_get_username(account->purple), account->address);
    info = purple_notify_user_info_new();
    purple_notify_user_info_add_pair_plaintext(info, "JID", jid);
    address_info(info, jid);
    if (enter(&frame)) {
        if (BarevIdentity_IdentifierOf(&account->identity, BarevIdentity_Key__typ, identifier, sizeof(identifier)) &&
            BarevIdentity_FingerprintOf(&account->identity, BarevIdentity_Key__typ, fingerprint, sizeof(fingerprint))) {
            purple_notify_user_info_add_pair_plaintext(info, "Ed25519 public key", (char *)identifier);
            purple_notify_user_info_add_pair_plaintext(info, "Identity fingerprint", (char *)fingerprint);
            if (BarevContactQR_Payload((CHAR *)jid, strlen(jid)+1, account->port,
                    identifier, sizeof(identifier), payload, sizeof(payload))) {
                Files_Bytes bytes = NULL;
                INT32 size = 0;
                purple_notify_user_info_add_pair_plaintext(info, "Contact URI", (char *)payload);
                if (BarevContactQR_Render(payload, sizeof(payload), &bytes, &size) &&
                        bytes && size > 0) {
                    guchar *copy = g_malloc(size);
                    memcpy(copy, bytes->data, size);
                    qr_id = purple_imgstore_add_with_id(copy, size, "barev-contact.png");
                    if (qr_id <= 0) { g_free(copy); qr_id = 0; }
                }
            }
            if (qr_id > 0) {
                char *markup = g_strdup_printf("<img id=\"%d\" alt=\"Barev contact QR code\"/>", qr_id);
                purple_notify_user_info_add_pair(info, "Contact QR code", markup);
                g_free(markup);
            } else {
                purple_notify_user_info_add_pair_plaintext(info, "Contact QR code",
                    "QR code unavailable. Share the address, listening port and public key separately.");
            }
            purple_notify_user_info_add_pair_plaintext(info, "Chat authentication", "New connections to pinned contacts require mutual TLS 1.3 and SASL EXTERNAL.");
        }
        leave(&frame);
    }
    purple_notify_userinfo(gc, jid, info, close_user_info, GINT_TO_POINTER(qr_id));
    purple_notify_user_info_destroy(info);
    g_free(jid);
}

static GList *account_actions(PurplePlugin *plugin, gpointer context)
{
    (void)plugin; (void)context;
    return g_list_append(NULL, purple_plugin_action_new("My Barev address", my_address));
}

static int pin_load(gpointer owner, const char *who, char key[65], char fingerprint[72])
{
    Account *account = owner;
    HostFrame frame;
    CHAR own[65];
    const char *ui = purple_core_get_ui();
    char *profile;
    int result = 3;
    if (account->closing || !purple_find_buddy(account->purple, who) || !enter(&frame)) return 3;
    profile = ui && strstr(ui, "haze") ? g_build_filename(g_get_home_dir(), ".purple", NULL) : g_strdup(purple_user_dir());
    if (BarevIdentity_IdentifierOf(&account->identity, BarevIdentity_Key__typ, own, sizeof(own)))
        result = BarevPeerPins_Load((CHAR *)profile, strlen(profile)+1, own, sizeof(own),
            (CHAR *)who, strlen(who)+1, (CHAR *)key, 65, (CHAR *)fingerprint, 72);
    g_free(profile); leave(&frame); return result;
}
static gboolean pin_describe(gpointer owner, const char *text, char key[65], char fingerprint[72])
{
    HostFrame frame;
    gboolean result;
    (void)owner;
    if (!enter(&frame)) return FALSE;
    result = BarevPeerPins_Describe((CHAR *)text, strlen(text)+1, (CHAR *)key, 65, (CHAR *)fingerprint, 72);
    leave(&frame); return result;
}
static int pin_save(gpointer owner, const char *who, const char *expected, const char *replacement)
{
    Account *account = owner;
    HostFrame frame;
    CHAR own[65];
    const char *ui = purple_core_get_ui();
    char *profile;
    int result = 3;
    if (account->closing || !purple_find_buddy(account->purple, who) || !enter(&frame)) return 3;
    profile = ui && strstr(ui, "haze") ? g_build_filename(g_get_home_dir(), ".purple", NULL) : g_strdup(purple_user_dir());
    if (BarevIdentity_IdentifierOf(&account->identity, BarevIdentity_Key__typ, own, sizeof(own)))
        result = BarevPeerPins_Save((CHAR *)profile, strlen(profile)+1, own, sizeof(own),
            (CHAR *)who, strlen(who)+1, (CHAR *)expected, strlen(expected)+1, (CHAR *)replacement, strlen(replacement)+1);
    g_free(profile); leave(&frame); return result;
}
static BarevPinUI *pin_ui(Account *account)
{
    if (!account || account->closing) return NULL;
    if (!account->pins) {
        BarevPinBackend backend = {account, pin_load, pin_describe, pin_save};
        account->pins = BarevPinUI_New(account->purple, &backend);
    }
    return account->pins;
}
static void peer_identity(PurpleBlistNode *node, gpointer data)
{
    PurpleBuddy *buddy = (PurpleBuddy *)node;
    PurpleConnection *gc;
    Account *account;
    (void)data;
    if (!PURPLE_BLIST_NODE_IS_BUDDY(node)) return;
    gc = purple_account_get_connection(purple_buddy_get_account(buddy));
    account = gc ? purple_connection_get_protocol_data(gc) : NULL;
    BarevPinUI_Open(pin_ui(account), purple_buddy_get_name(buddy));
}
static GList *buddy_menu(PurpleBlistNode *node)
{
    if (!PURPLE_BLIST_NODE_IS_BUDDY(node)) return NULL;
    return g_list_append(NULL, purple_menu_action_new("Peer identity...", (PurpleCallback)peer_identity, NULL, NULL));
}

static void get_info(PurpleConnection *gc, const char *who)
{
    PurpleBuddy *buddy = purple_find_buddy(purple_connection_get_account(gc), who);
    PurpleNotifyUserInfo *info;
    PurpleBuddyIcon *icon;
    PurpleStatus *status;
    const char *message;
    int id = 0;

    if (!buddy) return;
    info = purple_notify_user_info_new();
    purple_notify_user_info_add_pair_plaintext(info, "JID", purple_buddy_get_name(buddy));
    address_info(info, purple_buddy_get_name(buddy));
    BarevPinUI_Info(pin_ui(purple_connection_get_protocol_data(gc)), purple_buddy_get_name(buddy), info);
    status = purple_presence_get_active_status(purple_buddy_get_presence(buddy));
    message = status ? purple_status_get_attr_string(status, "message") : NULL;
    if (message && *message) purple_notify_user_info_add_pair_plaintext(info, "Status", message);
    icon = purple_buddy_get_icon(buddy);
    if (icon) {
        size_t length = 0;
        gconstpointer bytes = purple_buddy_icon_get_data(icon, &length);
        if (bytes && length && length <= BarevAvatar_maxBytes) {
            gpointer copy = g_malloc(length);
            memcpy(copy, bytes, length);
            id = purple_imgstore_add_with_id(copy, length, "avatar");
            if (id) {
                char *markup = g_strdup_printf("<img id=\"%d\" alt=\"avatar\"/>", id);
                purple_notify_user_info_add_pair(info, "Avatar", markup);
                g_free(markup);
            } else g_free(copy);
        }
    }
    if (!purple_notify_userinfo(gc, who, info, close_user_info, GINT_TO_POINTER(id)))
        close_user_info(GINT_TO_POINTER(id));
    purple_notify_user_info_destroy(info);
}
static gboolean load(PurplePlugin *plugin)
{
    HostFrame frame;
    (void)plugin;
    if (!dbus_service) dbus_service = BarevDBus_Start("org.barev.Native",
        BAREV_DBUS_NATIVE_PATH, "oberon", dbus_accounts, NULL);
    publishing_stopping = FALSE;
    if (dbus_service && !publishing_timer && enter(&frame)) {
        if (BarevPublishAccounts_Start()) publishing_timer = purple_timeout_add(25, publishing_tick, NULL);
        leave(&frame);
        if (publishing_timer) BarevDBus_SetPublishing(dbus_service, dbus_publishing, NULL);
    }
    return TRUE;
}
static gboolean unload(PurplePlugin *plugin)
{
    HostFrame frame;
    (void)plugin;
    if (depth || !protocol_idle()) return FALSE;
    publishing_stopping = TRUE;
    if (publishing_timer && purple_timeout_remove(publishing_timer)) publishing_timer = 0;
    if (!enter(&frame)) return FALSE;
    BarevPublishAccounts_Stop(); leave(&frame);
    BarevDBus_Stop(&dbus_service);
    return BarevPlugin_Idle();
}
static void destroy(PurplePlugin *plugin)
{ (void)plugin; BarevPlugin_Shutdown(); }

static PurplePluginProtocolInfo protocol = {
    .options = OPT_PROTO_NO_PASSWORD | OPT_PROTO_IM_IMAGE,
    .icon_spec = {"png,jpeg", 0, 0, 96, 96, BarevAvatar_maxBytes, PURPLE_ICON_SCALE_SEND | PURPLE_ICON_SCALE_DISPLAY},
    .list_icon = list_icon,
    .status_types = status_types,
    .status_text = status_text,
    .login = login,
    .close = disconnect,
    .send_im = send_im,
    .send_typing = send_typing,
    .get_info = get_info,
    .blist_node_menu = buddy_menu,
    .new_xfer = new_xfer,
    .send_file = send_file,
    .can_receive_file = can_receive_file,
    .set_status = set_status,
    .set_buddy_icon = set_buddy_icon,
    .add_buddy = add_buddy,
    .remove_buddy = remove_buddy,
    .normalize = normalize,
    .struct_size = sizeof(PurplePluginProtocolInfo)
};
static PurplePluginInfo info = {
    .magic = PURPLE_PLUGIN_MAGIC,
    .major_version = PURPLE_MAJOR_VERSION,
    .minor_version = PURPLE_MINOR_VERSION,
    .type = PURPLE_PLUGIN_PROTOCOL,
    .priority = PURPLE_PRIORITY_DEFAULT,
    .id = "prpl-voc-barev",
    .name = "VOC Barev",
    .version = BAREV_VERSION,
    .summary = "Yggdrasil peer streams in Oberon",
    .description = "Checked Yggdrasil streams, presence, avatars, UTF-8 messages, typing and file transfers in Oberon.",
    .homepage = "https://github.com/norayr/barev-purple-oberon",
    .load = load,
    .unload = unload,
    .destroy = destroy,
    .extra_info = &protocol,
    .actions = account_actions
};
static void init_plugin(PurplePlugin *plugin)
{
    (void)plugin;
    protocol.protocol_options = g_list_append(protocol.protocol_options,
        purple_account_option_string_new("Local Yggdrasil IPv6 (empty: detect)", "local_ipv6", ""));
    protocol.protocol_options = g_list_append(protocol.protocol_options,
        purple_account_option_int_new("Local port", "port", DEFAULT_PORT));
    protocol.protocol_options = g_list_append(protocol.protocol_options,
        purple_account_option_int_new("Default contact port", "peer_port", DEFAULT_PORT));
    protocol.protocol_options = BarevImageUI_Options(protocol.protocol_options);
}
PURPLE_INIT_PLUGIN(voc_barev, init_plugin, info)

#ifdef BAREV_PROTOCOL_TEST
static int32_t unit(void)
{
    HostFrame frame;
    INT32 result;
    if (!enter(&frame)) return -1;
    TestBarev__init();
    result = TestBarev_Run();
    Heap_GC(1);
    leave(&frame);
    return result;
}
static gboolean fixture(const char *local, const char *peer)
{
    HostFrame frame;
    CHAR ip[16];
    if (accounts || !local || !peer || strlen(local) >= 40 || strlen(peer) >= 40 || !enter(&frame)) return FALSE;
    if (!BarevAddress_ParseIP((CHAR *)local, strlen(local)+1, ip) || !BarevAddress_Yggdrasil(ip) ||
        !BarevAddress_ParseIP((CHAR *)peer, strlen(peer)+1, ip) || !BarevAddress_Yggdrasil(ip)) { leave(&frame); return FALSE; }
    g_strlcpy(fixture_local, local, sizeof(fixture_local));
    g_strlcpy(fixture_peer, peer, sizeof(fixture_peer));
    fixture_clock = -1;
    leave(&frame);
    return TRUE;
}
static int port(PurpleAccount *purple)
{
    Account *account = purple_account_get_connection(purple) ?
        purple_connection_get_protocol_data(purple_account_get_connection(purple)) : NULL;
    return account ? account->port : 0;
}
static void tick(PurpleAccount *purple, unsigned seconds)
{
    Account *account = purple_connection_get_protocol_data(purple_account_get_connection(purple));
    HostFrame frame;
    if (!account || seconds > 300 || !enter(&frame)) return;
    account_ref(account);
    while (seconds--) BarevStream_Tick(account->handle);
    {
        GList *item = account->pipes;
        while (item) {
            Pipe *pipe = item->data;
            item = item->next;
            if (!pipe->connecting && !flush(pipe)) destroy_pipe(pipe);
        }
    }
    reconcile(account);
    sync_contacts(account);
    leave(&frame);
    account_unref(account);
}
static unsigned connections(void) { return pipe_count; }
static void advance(PurpleAccount *purple, unsigned seconds)
{
    Account *account;
    if (seconds > 300 || !purple_account_get_connection(purple)) return;
    account = purple_connection_get_protocol_data(purple_account_get_connection(purple));
    if (!account || account->closing) return;
    if (fixture_clock < 0) fixture_clock = g_get_monotonic_time();
    fixture_clock += (gint64)seconds*1000000;
    step(account);
}
static int32_t certificate(PurpleAccount *purple, unsigned char *bytes, int32_t capacity)
{
    Account *account = purple_account_get_connection(purple) ?
        purple_connection_get_protocol_data(purple_account_get_connection(purple)) : NULL;
    HostFrame frame;
    GList *item;
    INT32 length = 0;
    if (!account || capacity <= 0 || !enter(&frame)) return 0;
    for (item = account->pipes; item && !length; item = item->next) {
        Pipe *pipe = item->data;
        if (pipe->tls) length = BarevTLS_Certificate(pipe->tls, bytes, capacity);
    }
    leave(&frame); return length;
}

static int security_status(PurpleAccount *purple, const char *who, char fingerprint[72])
{
    Account *account = purple_account_get_connection(purple) ?
        purple_connection_get_protocol_data(purple_account_get_connection(purple)) : NULL;
    fingerprint[0] = 0;
    return account ? security_describe(account, who, fingerprint) : BAREV_SECURITY_DISCONNECTED;
}

static void publishing_pause(gboolean paused)
{ if (g_thread_self() == owner_thread) fixture_publishing_pause = paused; }

static void profile_hold(gboolean held)
{ if (g_thread_self() == owner_thread) fixture_profile_hold = held; }

G_MODULE_EXPORT const BarevProtocolTestAPI *barev_protocol_test_api(void)
{
    static const BarevProtocolTestAPI api = {5, unit, fixture, port, tick, connections, advance, certificate, security_status, publishing_pause, profile_hold};
    return &api;
}
#endif
