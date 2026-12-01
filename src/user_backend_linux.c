// SPDX-License-Identifier: GPL-3.0-or-later
#define _POSIX_C_SOURCE 200809L
/**
 * @file user_backend_linux.c
 * @brief Linux logged-in session backend using systemd-logind D-Bus.
 *
 * Session identity comes directly from org.freedesktop.login1. Account display
 * names are resolved through the native user database. No loginctl command or
 * shell provider is involved.
 *
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#include "user_backend.h"

#include "app_config.h"
#include "common.h"

#include <pwd.h>
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

typedef struct {
    LsmUserSession session;
    uid_t uid;
    char object_path[LSM_PATH_LEN];
} LsmLinuxSessionRecord;

static GVariant *login_manager_call_on_bus(GDBusConnection *bus,
                                           const char *method,
                                           GVariant *parameters,
                                           const GVariantType *reply_type,
                                           int timeout_ms,
                                           GCancellable *cancellable,
                                           GError **error)
{
    if (!bus) return NULL;
    return g_dbus_connection_call_sync(
        bus,
        "org.freedesktop.login1",
        "/org/freedesktop/login1",
        "org.freedesktop.login1.Manager",
        method,
        parameters,
        reply_type,
        G_DBUS_CALL_FLAGS_NONE,
        timeout_ms,
        cancellable,
        error);
}

static GVariant *session_properties_on_bus(GDBusConnection *bus,
                                           const char *object_path,
                                           GCancellable *cancellable,
                                           GError **error)
{
    if (!bus) return NULL;
    GVariant *reply = g_dbus_connection_call_sync(
        bus,
        "org.freedesktop.login1",
        object_path,
        "org.freedesktop.DBus.Properties",
        "GetAll",
        g_variant_new("(s)", "org.freedesktop.login1.Session"),
        G_VARIANT_TYPE("(a{sv})"),
        G_DBUS_CALL_FLAGS_NONE,
        LSM_DBUS_QUERY_TIMEOUT_MS,
        cancellable,
        error);
    if (!reply) return NULL;
    GVariant *dictionary = g_variant_get_child_value(reply, 0U);
    g_variant_unref(reply);
    return dictionary;
}

/* Validate present native property types before invoking typed accessors.
 * Required identity/state fields must not become a fabricated local/online
 * session when the provider returns missing or malformed data. */
static bool property_types_valid(GVariant *dictionary)
{
    static const struct { const char *name; const char *signature; bool required; } fields[] = {
        {"State", "s", true}, {"Type", "s", false}, {"Class", "s", false},
        {"TTY", "s", false}, {"Display", "s", false}, {"RemoteHost", "s", false},
        {"Remote", "b", true}, {"Leader", "u", false}, {"Timestamp", "t", false}
    };
    for (size_t i = 0U; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        GVariant *value = g_variant_lookup_value(dictionary, fields[i].name, NULL);
        if (!value) {
            if (fields[i].required) return false;
            continue;
        }
        const bool valid = g_variant_is_of_type(value, G_VARIANT_TYPE(fields[i].signature));
        g_variant_unref(value);
        if (!valid) return false;
    }
    return true;
}

static void property_string(GVariant *dictionary, const char *key,
                            char *buffer, size_t buffer_size)
{
    GVariant *value = g_variant_lookup_value(dictionary, key, G_VARIANT_TYPE_STRING);
    if (!value) return;
    const char *text = g_variant_get_string(value, NULL);
    if (text) lsm_copy_string(buffer, buffer_size, text);
    g_variant_unref(value);
}

static gboolean property_boolean(GVariant *dictionary, const char *key)
{
    GVariant *value = g_variant_lookup_value(dictionary, key, G_VARIANT_TYPE_BOOLEAN);
    if (!value) return FALSE;
    const gboolean result = g_variant_get_boolean(value);
    g_variant_unref(value);
    return result;
}

static guint32 property_uint32(GVariant *dictionary, const char *key)
{
    GVariant *value = g_variant_lookup_value(dictionary, key, G_VARIANT_TYPE_UINT32);
    if (!value) return 0U;
    const guint32 result = g_variant_get_uint32(value);
    g_variant_unref(value);
    return result;
}

static guint64 property_uint64(GVariant *dictionary, const char *key)
{
    GVariant *value = g_variant_lookup_value(dictionary, key, G_VARIANT_TYPE_UINT64);
    if (!value) return 0U;
    const guint64 result = g_variant_get_uint64(value);
    g_variant_unref(value);
    return result;
}

static void fill_account_identity(LsmLinuxSessionRecord *record)
{
    if (!record) return;
    (void)snprintf(record->session.account_identity,
                   sizeof(record->session.account_identity),
                   "uid:%llu", (unsigned long long)record->uid);

    struct passwd password_record;
    struct passwd *password = NULL;
    char password_buffer[4096];
    const int status = getpwuid_r(
        record->uid, &password_record, password_buffer,
        sizeof(password_buffer), &password);
    if (status == 0 && password &&
        password->pw_gecos && password->pw_gecos[0]) {
        char gecos[LSM_NAME_LEN];
        lsm_copy_string(gecos, sizeof(gecos), password->pw_gecos);
        char *comma = strchr(gecos, ',');
        if (comma) *comma = '\0';
        lsm_copy_string(record->session.display_name,
                        sizeof(record->session.display_name), gecos);
    } else if (status == 0 && password &&
               password->pw_name && password->pw_name[0]) {
        lsm_copy_string(record->session.display_name,
                        sizeof(record->session.display_name),
                        password->pw_name);
    } else {
        lsm_copy_string(record->session.display_name,
                        sizeof(record->session.display_name),
                        record->session.username);
    }
}

static LsmLinuxSessionRecord *parse_session_list(GVariant *reply,
                                                 size_t *out_count)
{
    LsmLinuxSessionRecord *sessions = NULL;
    size_t count = 0U;
    size_t capacity = 0U;
    GVariantIter *iter = NULL;
    g_variant_get(reply, "(a(susso))", &iter);
    const char *id = NULL;
    const char *username = NULL;
    const char *seat = NULL;
    const char *path = NULL;
    guint32 uid = 0U;

    GHashTable *identities = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GHashTable *objects = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    int failure = 0;
    while (g_variant_iter_loop(iter, "(&su&s&s&o)", &id, &uid, &username,
                               &seat, &path)) {
        /* Never truncate a control identity or merge distinct sessions. */
        if (!*id || strlen(id) >= sizeof(sessions[0].session.id) ||
            strlen(username) >= sizeof(sessions[0].session.username) ||
            strlen(seat) >= sizeof(sessions[0].session.seat) ||
            strlen(path) >= sizeof(sessions[0].object_path) ||
            !g_hash_table_add(identities, g_strdup(id)) ||
            !g_hash_table_add(objects, g_strdup(path))) {
            failure = EINVAL;
            break;
        }
        if (!lsm_array_reserve((void **)&sessions, &capacity,
                               sizeof(*sessions), count + 1U, 8U)) {
            failure = ENOMEM;
            break;
        }
        LsmLinuxSessionRecord *record = &sessions[count++];
        memset(record, 0, sizeof(*record));
        record->uid = (uid_t)uid;
        lsm_copy_string(record->session.id, sizeof(record->session.id), id);
        lsm_copy_string(record->session.username, sizeof(record->session.username), username);
        lsm_copy_string(record->session.seat, sizeof(record->session.seat), seat);
        lsm_copy_string(record->object_path, sizeof(record->object_path), path);
        fill_account_identity(record);
    }
    g_variant_iter_free(iter);
    g_hash_table_destroy(identities);
    g_hash_table_destroy(objects);
    if (failure) {
        free(sessions);
        sessions = NULL;
        count = 0U;
    }
    *out_count = count;
    errno = failure;
    return sessions;
}

static LsmLinuxSessionRecord *collect_sessions(GDBusConnection *bus,
                                               GCancellable *cancellable,
                                               size_t *out_count,
                                               GError **error)
{
    *out_count = 0U;
    GVariant *reply = login_manager_call_on_bus(
        bus, "ListSessions", NULL, G_VARIANT_TYPE("(a(susso))"), LSM_DBUS_QUERY_TIMEOUT_MS,
        cancellable, error);
    if (!reply) return NULL;

    LsmLinuxSessionRecord *sessions = parse_session_list(reply, out_count);
    const int failure = errno;
    g_variant_unref(reply);
    if (failure) {
        if (failure == ENOMEM)
            g_set_error_literal(error, G_FILE_ERROR, G_FILE_ERROR_NOMEM,
                                "Unable to allocate complete session inventory");
        else
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                                "Malformed or duplicate native session identity");
        return NULL;
    }
    for (size_t index = 0U; index < *out_count; index++) {
        if (g_cancellable_set_error_if_cancelled(cancellable, error)) {
            free(sessions);
            *out_count = 0U;
            return NULL;
        }
        LsmLinuxSessionRecord *record = &sessions[index];
        LsmUserSession *session = &record->session;
        GVariant *properties = session_properties_on_bus(
            bus, record->object_path, cancellable, error);
        if (!properties || !property_types_valid(properties)) {
            if (properties) {
                g_variant_unref(properties);
                g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                                    "Malformed native session properties");
            }
            free(sessions);
            *out_count = 0U;
            return NULL;
        }
        {
            property_string(properties, "State", session->state,
                            sizeof(session->state));
            property_string(properties, "Type", session->type,
                            sizeof(session->type));
            property_string(properties, "Class", session->session_class,
                            sizeof(session->session_class));
            property_string(properties, "TTY", session->tty,
                            sizeof(session->tty));
            property_string(properties, "Display", session->display,
                            sizeof(session->display));
            property_string(properties, "RemoteHost", session->remote_host,
                            sizeof(session->remote_host));
            session->remote = property_boolean(properties, "Remote");
            session->leader =
                (LsmProcessId)property_uint32(properties, "Leader");
            session->timestamp_usec =
                (uint64_t)property_uint64(properties, "Timestamp");
            g_variant_unref(properties);
        }
        if (!session->state[0]) {
            free(sessions);
            *out_count = 0U;
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                                "Missing native session state");
            return NULL;
        }
        if (!session->type[0])
            lsm_copy_string(session->type, sizeof(session->type), "unspecified");
    }
    if (g_cancellable_set_error_if_cancelled(cancellable, error)) {
        free(sessions);
        *out_count = 0U;
        return NULL;
    }
    return sessions;
}

bool lsm_user_backend_collect_on_bus(GDBusConnection *bus,
                                     LsmUserSession **out_sessions,
                                     size_t *out_count,
                                     GCancellable *cancellable,
                                     GError **error)
{
    if (!out_sessions || !out_count) return false;
    *out_sessions = NULL;
    *out_count = 0U;
    if (!bus) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "No session-manager connection");
        return false;
    }

    GError *collect_error = NULL;
    size_t count = 0U;
    LsmLinuxSessionRecord *native =
        collect_sessions(bus, cancellable, &count, &collect_error);
    if (collect_error) {
        if (error) *error = collect_error;
        else g_error_free(collect_error);
        free(native);
        return false;
    }

    LsmUserSession *sessions =
        count > 0U ? calloc(count, sizeof(*sessions)) : NULL;
    if (count > 0U && !sessions) {
        free(native);
        g_set_error_literal(error, G_FILE_ERROR, G_FILE_ERROR_NOMEM,
                            "Unable to allocate complete session inventory");
        return false;
    }
    for (size_t index = 0U; index < count; index++)
        sessions[index] = native[index].session;
    free(native);

    *out_sessions = sessions;
    *out_count = count;
    return true;
}

bool lsm_user_backend_collect(LsmUserSession **out_sessions,
                              size_t *out_count,
                              GCancellable *cancellable,
                              GError **error)
{
    if (!out_sessions || !out_count) return false;
    *out_sessions = NULL;
    *out_count = 0U;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, cancellable, error);
    if (!bus) return false;
    const bool okay = lsm_user_backend_collect_on_bus(
        bus, out_sessions, out_count, cancellable, error);
    g_object_unref(bus);
    return okay;
}

bool lsm_user_backend_terminate_on_bus(GDBusConnection *bus,
                                       const char *session_id,
                                       GCancellable *cancellable,
                                       GError **error)
{
    if (!bus || !session_id || !session_id[0] ||
        strlen(session_id) >= sizeof(((LsmUserSession *)0)->id)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Invalid session termination identity");
        return false;
    }
    GVariant *parameters =
        g_variant_ref_sink(g_variant_new("(s)", session_id));
    GVariant *reply = login_manager_call_on_bus(
        bus, "TerminateSession", parameters, G_VARIANT_TYPE("()"),
        LSM_DBUS_ACTION_TIMEOUT_MS, cancellable, error);
    g_variant_unref(parameters);
    if (!reply) return false;
    g_variant_unref(reply);
    return true;
}

bool lsm_user_backend_terminate_session(const char *session_id,
                                        GCancellable *cancellable,
                                        GError **error)
{
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, cancellable, error);
    if (!bus) return false;
    const bool okay = lsm_user_backend_terminate_on_bus(
        bus, session_id, cancellable, error);
    g_object_unref(bus);
    return okay;
}

void lsm_user_backend_free(LsmUserSession *sessions)
{
    free(sessions);
}
