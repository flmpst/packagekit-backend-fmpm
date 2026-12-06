/*
 * PackageKit backend for FMPM v2 (FlmpLinux)
 * Links against libfmpm.so (fmpm.h v2 C ABI) — zero direct SQLite/filesystem access.
 */

#include <glib.h>
#include <pk-backend.h>
#include <pk-backend-job.h>
#include <fmpm.h>
#include <string.h>

typedef struct {
    fmpm_client_handle_t client;
    GMutex               lock;
} PkBackendFmpmPrivate;

static PkBackendFmpmPrivate *priv = NULL;

const gchar *
pk_backend_get_description(PkBackend *backend)
{
    (void)backend;
    return "FMPM v2 Package Manager Backend (FlmpLinux)";
}

const gchar *
pk_backend_get_author(PkBackend *backend)
{
    (void)backend;
    return "FlmpLinux Team <alhsk@flmp.local>";
}

gchar **
pk_backend_get_mime_types(PkBackend *backend)
{
    const gchar *mime_types[] = {
        "application/x-flp",
        NULL
    };
    (void)backend;
    return g_strdupv((gchar **)mime_types);
}

PkBitfield
pk_backend_get_roles(PkBackend *backend)
{
    (void)backend;
    return pk_bitfield_from_enums(
        PK_ROLE_ENUM_REFRESH_CACHE,
        PK_ROLE_ENUM_SEARCH_NAME,
        PK_ROLE_ENUM_SEARCH_DETAILS,
        PK_ROLE_ENUM_RESOLVE,
        PK_ROLE_ENUM_GET_DETAILS,
        PK_ROLE_ENUM_GET_REPO_LIST,
        PK_ROLE_ENUM_REPO_SET_DATA,
        PK_ROLE_ENUM_INSTALL_FILES,
        PK_ROLE_ENUM_GET_UPDATES,
        PK_ROLE_ENUM_UPDATE_PACKAGES,
        -1
    );
}

void
pk_backend_initialize(GKeyFile *conf, PkBackend *backend)
{
    fmpm_err_t err = FMPM_OK;
    (void)conf;
    (void)backend;

    if (fmpm_abi_version() != FMPM_ABI_VERSION) {
        g_warning("libfmpm ABI mismatch: expected %u, got %u",
                  FMPM_ABI_VERSION, fmpm_abi_version());
        return;
    }

    priv = g_new0(PkBackendFmpmPrivate, 1);
    g_mutex_init(&priv->lock);
    priv->client = fmpm_client_open(NULL, &err);
    if (priv->client == 0 || err != FMPM_OK) {
        g_warning("failed to initialize libfmpm client (err=%d)", (int)err);
        priv->client = 0;
    }
}

void
pk_backend_destroy(PkBackend *backend)
{
    (void)backend;
    if (priv == NULL)
        return;
    g_mutex_lock(&priv->lock);
    if (priv->client != 0) {
        fmpm_client_free(priv->client);
        priv->client = 0;
    }
    g_mutex_unlock(&priv->lock);
    g_mutex_clear(&priv->lock);
    g_free(priv);
    priv = NULL;
}

static gboolean
ensure_client(PkBackendJob *job)
{
    if (priv == NULL || priv->client == 0) {
        pk_backend_job_error_code(job, PK_ERROR_ENUM_INTERNAL_ERROR,
                                  "libfmpm client is not initialized");
        return FALSE;
    }
    return TRUE;
}

static void
emit_pkg_list(PkBackendJob *job, fmpm_pkg_list_handle_t list, PkInfoEnum info_enum)
{
    size_t count = fmpm_pkg_list_count(list);
    for (size_t i = 0; i < count; i++) {
        fmpm_pkg_info_t info;
        memset(&info, 0, sizeof(info));
        info.struct_size = sizeof(info);
        if (fmpm_pkg_list_get(list, i, &info) != FMPM_OK)
            continue;
        g_autofree gchar *pkg_id = pk_package_id_build(
            info.name,
            info.version,
            info.arch,
            info.repository[0] != '\0' ? info.repository : "installed"
        );
        pk_backend_job_package(job, info_enum, pkg_id, info.description);
    }
}

static void
check_and_emit_restart(PkBackendJob *job)
{
    fmpm_status_t st;
    memset(&st, 0, sizeof(st));
    st.struct_size = sizeof(st);
    if (fmpm_client_status(priv->client, &st) != FMPM_OK)
        return;
    if (st.has_offline_plan || st.needs_reboot) {
        pk_backend_job_require_restart(job, PK_RESTART_ENUM_SYSTEM, "fmpm;;;");
    }
}

/* --- Refresh Cache --- */
static void
refresh_cache_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    (void)params;
    (void)user_data;
    if (!ensure_client(job))
        return;

    pk_backend_job_set_status(job, PK_STATUS_ENUM_REFRESH_CACHE);
    g_mutex_lock(&priv->lock);
    fmpm_err_t rc = fmpm_client_sync_repos(priv->client);
    const gchar *err_msg = fmpm_client_last_error(priv->client);
    if (rc != FMPM_OK) {
        pk_backend_job_error_code(job, PK_ERROR_ENUM_REPO_NOT_AVAILABLE,
                                  "Failed to sync repositories: %s", err_msg);
    }
    g_mutex_unlock(&priv->lock);
}

void
pk_backend_refresh_cache(PkBackend *backend, PkBackendJob *job, gboolean force)
{
    (void)backend;
    (void)force;
    pk_backend_job_thread_create(job, refresh_cache_thread, NULL, NULL);
}

/* --- Search Names / Details --- */
static void
search_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    PkBitfield filters = 0;
    g_autofree gchar **values = NULL;
    (void)user_data;

    if (!ensure_client(job))
        return;

    g_variant_get(params, "(t^a&s)", &filters, &values);
    (void)filters;
    pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);

    g_mutex_lock(&priv->lock);
    for (guint i = 0; values != NULL && values[i] != NULL; i++) {
        fmpm_pkg_list_handle_t list = 0;
        if (fmpm_client_search_packages(priv->client, values[i], &list) == FMPM_OK && list != 0) {
            emit_pkg_list(job, list, PK_INFO_ENUM_AVAILABLE);
            fmpm_pkg_list_free(list);
        }
    }
    g_mutex_unlock(&priv->lock);
}

void
pk_backend_search_names(PkBackend *backend, PkBackendJob *job, PkBitfield filters, gchar **values)
{
    (void)backend;
    (void)filters;
    (void)values;
    pk_backend_job_thread_create(job, search_thread, NULL, NULL);
}

void
pk_backend_search_details(PkBackend *backend, PkBackendJob *job, PkBitfield filters, gchar **values)
{
    (void)backend;
    (void)filters;
    (void)values;
    pk_backend_job_thread_create(job, search_thread, NULL, NULL);
}

/* --- Resolve --- */
static void
resolve_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    PkBitfield filters = 0;
    g_autofree gchar **packages = NULL;
    (void)user_data;

    if (!ensure_client(job))
        return;

    g_variant_get(params, "(t^a&s)", &filters, &packages);
    (void)filters;
    pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);

    g_mutex_lock(&priv->lock);
    for (guint i = 0; packages != NULL && packages[i] != NULL; i++) {
        fmpm_pkg_list_handle_t single = 0;
        if (fmpm_client_get_package(priv->client, packages[i], &single) == FMPM_OK && single != 0) {
            emit_pkg_list(job, single, PK_INFO_ENUM_AVAILABLE);
            fmpm_pkg_list_free(single);
        }
    }
    g_mutex_unlock(&priv->lock);
}

void
pk_backend_resolve(PkBackend *backend, PkBackendJob *job, PkBitfield filters, gchar **packages)
{
    (void)backend;
    (void)filters;
    (void)packages;
    pk_backend_job_thread_create(job, resolve_thread, NULL, NULL);
}

/* --- Get Details --- */
static void
get_details_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    g_autofree gchar **package_ids = NULL;
    (void)user_data;

    if (!ensure_client(job))
        return;

    g_variant_get(params, "(^a&s)", &package_ids);
    pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);

    g_mutex_lock(&priv->lock);
    for (guint i = 0; package_ids != NULL && package_ids[i] != NULL; i++) {
        g_auto(GStrv) split = pk_package_id_split(package_ids[i]);
        if (split == NULL || split[PK_PACKAGE_ID_NAME] == NULL)
            continue;

        fmpm_pkg_list_handle_t single = 0;
        if (fmpm_client_get_package(priv->client, split[PK_PACKAGE_ID_NAME], &single) == FMPM_OK && single != 0) {
            fmpm_pkg_info_t info;
            memset(&info, 0, sizeof(info));
            info.struct_size = sizeof(info);
            if (fmpm_pkg_list_get(single, 0, &info) == FMPM_OK) {
                pk_backend_job_details(
                    job,
                    package_ids[i],
                    info.description,
                    "Unknown",
                    PK_GROUP_ENUM_SYSTEM,
                    info.description,
                    "",
                    0
                );
            }
            fmpm_pkg_list_free(single);
        }
    }
    g_mutex_unlock(&priv->lock);
}

void
pk_backend_get_details(PkBackend *backend, PkBackendJob *job, gchar **package_ids)
{
    (void)backend;
    (void)package_ids;
    pk_backend_job_thread_create(job, get_details_thread, NULL, NULL);
}

/* --- Repo List & Management --- */
static void
get_repo_list_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    (void)params;
    (void)user_data;
    if (!ensure_client(job))
        return;

    pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);
    g_mutex_lock(&priv->lock);
    fmpm_repo_list_handle_t list = 0;
    if (fmpm_client_list_repos(priv->client, &list) == FMPM_OK && list != 0) {
        size_t count = fmpm_repo_list_count(list);
        for (size_t i = 0; i < count; i++) {
            fmpm_repo_info_t r;
            memset(&r, 0, sizeof(r));
            r.struct_size = sizeof(r);
            if (fmpm_repo_list_get(list, i, &r) == FMPM_OK) {
                g_autofree gchar *desc = g_strdup_printf("%s (priority %d)", r.url, (int)r.priority);
                pk_backend_job_repo_detail(job, r.name, desc, TRUE);
            }
        }
        fmpm_repo_list_free(list);
    }
    g_mutex_unlock(&priv->lock);
}

void
pk_backend_get_repo_list(PkBackend *backend, PkBackendJob *job, PkBitfield filters)
{
    (void)backend;
    (void)filters;
    pk_backend_job_thread_create(job, get_repo_list_thread, NULL, NULL);
}

static void
repo_set_data_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    const gchar *repo_id = NULL;
    const gchar *parameter = NULL;
    const gchar *value = NULL;
    (void)user_data;

    if (!ensure_client(job))
        return;

    g_variant_get(params, "(&s&s&s)", &repo_id, &parameter, &value);
    g_mutex_lock(&priv->lock);
    fmpm_err_t rc = FMPM_OK;
    if (g_strcmp0(parameter, "remove") == 0) {
        rc = fmpm_client_repo_remove(priv->client, repo_id);
    } else if (g_strcmp0(parameter, "url") == 0) {
        rc = fmpm_client_repo_add(priv->client, repo_id, value, 50);
    } else {
        pk_backend_job_error_code(job, PK_ERROR_ENUM_NOT_SUPPORTED,
                                  "Unsupported repo parameter: %s", parameter);
        g_mutex_unlock(&priv->lock);
        return;
    }
    if (rc != FMPM_OK) {
        pk_backend_job_error_code(job, PK_ERROR_ENUM_REPO_CONFIGURATION_ERROR,
                                  "Repo update failed: %s", fmpm_client_last_error(priv->client));
    }
    g_mutex_unlock(&priv->lock);
}

void
pk_backend_repo_set_data(PkBackend *backend, PkBackendJob *job,
                         const gchar *repo_id, const gchar *parameter, const gchar *value)
{
    (void)backend;
    (void)repo_id;
    (void)parameter;
    (void)value;
    pk_backend_job_thread_create(job, repo_set_data_thread, NULL, NULL);
}

/* --- Install Local .flp Files --- */
static void
install_files_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    PkBitfield tx_flags = 0;
    g_autofree gchar **full_paths = NULL;
    (void)user_data;

    if (!ensure_client(job))
        return;

    g_variant_get(params, "(t^a&s)", &tx_flags, &full_paths);
    (void)tx_flags;

    size_t count = 0;
    while (full_paths != NULL && full_paths[count] != NULL)
        count++;
    if (count == 0) {
        pk_backend_job_error_code(job, PK_ERROR_ENUM_LOCAL_INSTALL_FAILED, "No .flp files provided");
        return;
    }

    pk_backend_job_set_status(job, PK_STATUS_ENUM_INSTALL);
    g_mutex_lock(&priv->lock);
    fmpm_err_t rc = fmpm_client_install_local(
        priv->client,
        (const char **)full_paths,
        count,
        FMPM_INSTALL_MANUAL
    );
    if (rc != FMPM_OK) {
        pk_backend_job_error_code(job, PK_ERROR_ENUM_LOCAL_INSTALL_FAILED,
                                  "FMPM local install failed: %s", fmpm_client_last_error(priv->client));
    } else {
        check_and_emit_restart(job);
    }
    g_mutex_unlock(&priv->lock);
}

void
pk_backend_install_files(PkBackend *backend, PkBackendJob *job,
                         PkBitfield transaction_flags, gchar **full_paths)
{
    (void)backend;
    (void)transaction_flags;
    (void)full_paths;
    pk_backend_job_thread_create(job, install_files_thread, NULL, NULL);
}

/* --- Offline Updates Status / Apply --- */
static void
get_updates_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    (void)params;
    (void)user_data;
    if (!ensure_client(job))
        return;

    pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);
    g_mutex_lock(&priv->lock);
    check_and_emit_restart(job);
    g_mutex_unlock(&priv->lock);
}

void
pk_backend_get_updates(PkBackend *backend, PkBackendJob *job, PkBitfield filters)
{
    (void)backend;
    (void)filters;
    pk_backend_job_thread_create(job, get_updates_thread, NULL, NULL);
}

static void
update_packages_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    (void)params;
    (void)user_data;
    if (!ensure_client(job))
        return;

    pk_backend_job_set_status(job, PK_STATUS_ENUM_UPDATE);
    g_mutex_lock(&priv->lock);
    fmpm_status_t st;
    memset(&st, 0, sizeof(st));
    st.struct_size = sizeof(st);
    if (fmpm_client_status(priv->client, &st) == FMPM_OK && st.has_offline_plan) {
        if (fmpm_client_apply_offline(priv->client) != FMPM_OK) {
            pk_backend_job_error_code(job, PK_ERROR_ENUM_TRANSACTION_ERROR,
                                      "Offline update failed: %s", fmpm_client_last_error(priv->client));
        } else {
            check_and_emit_restart(job);
        }
    }
    g_mutex_unlock(&priv->lock);
}

void
pk_backend_update_packages(PkBackend *backend, PkBackendJob *job,
                           PkBitfield transaction_flags, gchar **package_ids)
{
    (void)backend;
    (void)transaction_flags;
    (void)package_ids;
    pk_backend_job_thread_create(job, update_packages_thread, NULL, NULL);
}
