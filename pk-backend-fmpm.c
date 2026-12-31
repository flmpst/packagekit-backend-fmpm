/*
 * PackageKit backend for FMPM v2 (FlmpLinux)
 * Links against libfmpm.so (fmpm.h v2 C ABI) — zero direct SQLite/filesystem access.
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <string.h>
#include <fmpm.h>
#include "pk-backend-compat.h"

/*
 * Optional libfmpm v2 extension: list installed packages.
 * Resolved dynamically via dlsym so this plugin still compiles and runs against
 * older libfmpm.so builds that do not yet export fmpm_client_list_installed().
 */
typedef fmpm_err_t (*fmpm_list_installed_fn)(fmpm_client_handle_t client,
                                             fmpm_pkg_list_handle_t *out_list);

typedef struct {
    fmpm_client_handle_t   client;
    fmpm_list_installed_fn list_installed_fn;
    GMutex                 lock;
} PkBackendFmpmPrivate;

static PkBackendFmpmPrivate *priv = NULL;

static inline const gchar *
nonnull(const char *s)
{
    return s != NULL ? s : "";
}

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
pk_backend_get_filters(PkBackend *backend)
{
    (void)backend;
    return pk_bitfield_from_enums(
        PK_FILTER_ENUM_INSTALLED,
        PK_FILTER_ENUM_NOT_INSTALLED,
        PK_FILTER_ENUM_ARCH,
        -1
    );
}

PkBitfield
pk_backend_get_roles(PkBackend *backend)
{
    (void)backend;
    return pk_bitfield_from_enums(
        PK_ROLE_ENUM_REFRESH_CACHE,
        PK_ROLE_ENUM_GET_PACKAGES,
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
    priv->list_installed_fn = (fmpm_list_installed_fn)dlsym(RTLD_DEFAULT, "fmpm_client_list_installed");

    priv->client = fmpm_client_open(NULL, &err);
    if (priv->client == 0 || err != FMPM_OK) {
        g_warning("failed to initialize libfmpm client (err=%d); will retry on demand", (int)err);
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

/* Must be called WITHOUT holding priv->lock; retries fmpm_client_open if needed. */
static gboolean
ensure_client(PkBackendJob *job)
{
    if (priv == NULL) {
        pk_backend_job_error_code(job, PK_ERROR_ENUM_INTERNAL_ERROR,
                                  "libfmpm backend is not initialized");
        return FALSE;
    }

    g_mutex_lock(&priv->lock);
    if (priv->client == 0) {
        fmpm_err_t err = FMPM_OK;
        priv->client = fmpm_client_open(NULL, &err);
        if (priv->client == 0 || err != FMPM_OK) {
            priv->client = 0;
            g_mutex_unlock(&priv->lock);
            pk_backend_job_error_code(job, PK_ERROR_ENUM_INTERNAL_ERROR,
                                      "failed to open libfmpm client (err=%d)", (int)err);
            return FALSE;
        }
    }
    g_mutex_unlock(&priv->lock);
    return TRUE;
}

static gboolean
filter_allows(PkBitfield filters, gboolean is_installed)
{
    if (is_installed && pk_bitfield_contain(filters, PK_FILTER_ENUM_NOT_INSTALLED))
        return FALSE;
    if (!is_installed && pk_bitfield_contain(filters, PK_FILTER_ENUM_INSTALLED))
        return FALSE;
    return TRUE;
}

/* Build a hash table of installed "name\tarch" -> version (owned strings). Caller holds priv->lock. */
static GHashTable *
load_installed_map_locked(void)
{
    GHashTable *map = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    if (priv->list_installed_fn == NULL)
        return map;

    fmpm_pkg_list_handle_t list = 0;
    if (priv->list_installed_fn(priv->client, &list) != FMPM_OK || list == 0)
        return map;

    size_t count = fmpm_pkg_list_count(list);
    for (size_t i = 0; i < count; i++) {
        fmpm_pkg_info_t info;
        memset(&info, 0, sizeof(info));
        info.struct_size = sizeof(info);
        if (fmpm_pkg_list_get(list, i, &info) != FMPM_OK)
            continue;
        gchar *key = g_strdup_printf("%s\t%s", nonnull(info.name), nonnull(info.arch));
        g_hash_table_replace(map, key, g_strdup(nonnull(info.version)));
    }
    fmpm_pkg_list_free(list);
    return map;
}

static void
emit_pkg_list_filtered(PkBackendJob *job,
                       fmpm_pkg_list_handle_t list,
                       PkBitfield filters,
                       GHashTable *installed_map,
                       const gchar *required_arch)
{
    size_t count = fmpm_pkg_list_count(list);
    for (size_t i = 0; i < count; i++) {
        fmpm_pkg_info_t info;
        memset(&info, 0, sizeof(info));
        info.struct_size = sizeof(info);
        if (fmpm_pkg_list_get(list, i, &info) != FMPM_OK)
            continue;

        const gchar *name = nonnull(info.name);
        const gchar *ver  = nonnull(info.version);
        const gchar *arch = nonnull(info.arch);
        const gchar *desc = nonnull(info.description);
        const gchar *repo = nonnull(info.repository);

        if (required_arch != NULL && required_arch[0] != '\0' && g_strcmp0(arch, required_arch) != 0)
            continue;

        gboolean is_installed = FALSE;
        if (installed_map != NULL) {
            g_autofree gchar *key = g_strdup_printf("%s\t%s", name, arch);
            const gchar *inst_ver = g_hash_table_lookup(installed_map, key);
            if (inst_ver != NULL && g_strcmp0(inst_ver, ver) == 0)
                is_installed = TRUE;
        }

        if (!filter_allows(filters, is_installed))
            continue;

        PkInfoEnum pk_info = is_installed ? PK_INFO_ENUM_INSTALLED : PK_INFO_ENUM_AVAILABLE;
        const gchar *data = is_installed ? "installed" : (repo[0] != '\0' ? repo : "flmp");
        g_autofree gchar *pkg_id = pk_package_id_build(name, ver, arch, data);
        pk_backend_job_package(job, pk_info, pkg_id, desc);
    }
}

/* Split "name:arch" into pure name and optional arch. Caller frees both. */
static void
split_name_arch(const gchar *spec, gchar **out_name, gchar **out_arch)
{
    const gchar *colon = strchr(spec, ':');
    if (colon != NULL) {
        *out_name = g_strndup(spec, (gsize)(colon - spec));
        *out_arch = g_strdup(colon + 1);
    } else {
        *out_name = g_strdup(spec);
        *out_arch = NULL;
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
    const gchar *err_msg = nonnull(fmpm_client_last_error(priv->client));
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

/* --- Get Packages --- */
static void
get_packages_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    PkBitfield filters = 0;
    (void)user_data;

    if (!ensure_client(job))
        return;

    g_variant_get(params, "(t)", &filters);
    pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);

    g_mutex_lock(&priv->lock);
    if (priv->list_installed_fn != NULL && filter_allows(filters, TRUE)) {
        fmpm_pkg_list_handle_t list = 0;
        if (priv->list_installed_fn(priv->client, &list) == FMPM_OK && list != 0) {
            size_t count = fmpm_pkg_list_count(list);
            for (size_t i = 0; i < count; i++) {
                fmpm_pkg_info_t info;
                memset(&info, 0, sizeof(info));
                info.struct_size = sizeof(info);
                if (fmpm_pkg_list_get(list, i, &info) != FMPM_OK)
                    continue;
                g_autofree gchar *pkg_id = pk_package_id_build(
                    nonnull(info.name),
                    nonnull(info.version),
                    nonnull(info.arch),
                    "installed"
                );
                pk_backend_job_package(job, PK_INFO_ENUM_INSTALLED, pkg_id, nonnull(info.description));
            }
            fmpm_pkg_list_free(list);
        }
    }
    g_mutex_unlock(&priv->lock);
}

void
pk_backend_get_packages(PkBackend *backend, PkBackendJob *job, PkBitfield filters)
{
    (void)backend;
    (void)filters;
    pk_backend_job_thread_create(job, get_packages_thread, NULL, NULL);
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
    pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);

    g_mutex_lock(&priv->lock);
    g_autoptr(GHashTable) installed_map = load_installed_map_locked();
    for (guint i = 0; values != NULL && values[i] != NULL; i++) {
        fmpm_pkg_list_handle_t list = 0;
        if (fmpm_client_search_packages(priv->client, values[i], &list) == FMPM_OK && list != 0) {
            emit_pkg_list_filtered(job, list, filters, installed_map, NULL);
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
    pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);

    g_mutex_lock(&priv->lock);
    g_autoptr(GHashTable) installed_map = load_installed_map_locked();

    /* Also keep full installed list when available so locally installed packages
     * not present in repo_packages still resolve cleanly. */
    fmpm_pkg_list_handle_t inst_list = 0;
    if (priv->list_installed_fn != NULL && filter_allows(filters, TRUE)) {
        (void)priv->list_installed_fn(priv->client, &inst_list);
    }

    for (guint i = 0; packages != NULL && packages[i] != NULL; i++) {
        g_autofree gchar *pure_name = NULL;
        g_autofree gchar *req_arch  = NULL;
        split_name_arch(packages[i], &pure_name, &req_arch);

        gboolean emitted_installed = FALSE;
        if (inst_list != 0) {
            size_t count = fmpm_pkg_list_count(inst_list);
            for (size_t j = 0; j < count; j++) {
                fmpm_pkg_info_t info;
                memset(&info, 0, sizeof(info));
                info.struct_size = sizeof(info);
                if (fmpm_pkg_list_get(inst_list, j, &info) != FMPM_OK)
                    continue;
                if (g_strcmp0(nonnull(info.name), pure_name) != 0)
                    continue;
                if (req_arch != NULL && req_arch[0] != '\0' &&
                    g_strcmp0(nonnull(info.arch), req_arch) != 0)
                    continue;
                g_autofree gchar *pkg_id = pk_package_id_build(
                    nonnull(info.name),
                    nonnull(info.version),
                    nonnull(info.arch),
                    "installed"
                );
                pk_backend_job_package(job, PK_INFO_ENUM_INSTALLED, pkg_id, nonnull(info.description));
                emitted_installed = TRUE;
            }
        }

        if (!emitted_installed && filter_allows(filters, FALSE)) {
            fmpm_pkg_list_handle_t single = 0;
            if (fmpm_client_get_package(priv->client, pure_name, &single) == FMPM_OK && single != 0) {
                emit_pkg_list_filtered(job, single, filters, installed_map, req_arch);
                fmpm_pkg_list_free(single);
            }
        }
    }

    if (inst_list != 0)
        fmpm_pkg_list_free(inst_list);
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
                const gchar *desc = nonnull(info.description);
                pk_backend_job_details(
                    job,
                    package_ids[i],
                    desc,
                    "Unknown",
                    PK_GROUP_ENUM_SYSTEM,
                    desc,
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
                g_autofree gchar *desc = g_strdup_printf("%s (priority %d)",
                                                         nonnull(r.url), (int)r.priority);
                pk_backend_job_repo_detail(job, nonnull(r.name), desc, TRUE);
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
                                  "Repo update failed: %s", nonnull(fmpm_client_last_error(priv->client)));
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
                                  "FMPM local install failed: %s", nonnull(fmpm_client_last_error(priv->client)));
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

/* --- Updates Check & Offline Apply --- */
static void
get_updates_thread(PkBackendJob *job, GVariant *params, gpointer user_data)
{
    (void)params;
    (void)user_data;
    if (!ensure_client(job))
        return;

    pk_backend_job_set_status(job, PK_STATUS_ENUM_QUERY);
    g_mutex_lock(&priv->lock);

    if (priv->list_installed_fn != NULL) {
        fmpm_pkg_list_handle_t inst_list = 0;
        if (priv->list_installed_fn(priv->client, &inst_list) == FMPM_OK && inst_list != 0) {
            size_t count = fmpm_pkg_list_count(inst_list);
            for (size_t i = 0; i < count; i++) {
                fmpm_pkg_info_t inst;
                memset(&inst, 0, sizeof(inst));
                inst.struct_size = sizeof(inst);
                if (fmpm_pkg_list_get(inst_list, i, &inst) != FMPM_OK)
                    continue;

                fmpm_pkg_list_handle_t single = 0;
                if (fmpm_client_get_package(priv->client, nonnull(inst.name), &single) != FMPM_OK || single == 0)
                    continue;

                fmpm_pkg_info_t repo_pkg;
                memset(&repo_pkg, 0, sizeof(repo_pkg));
                repo_pkg.struct_size = sizeof(repo_pkg);
                if (fmpm_pkg_list_get(single, 0, &repo_pkg) == FMPM_OK) {
                    const gchar *inst_ver = nonnull(inst.version);
                    const gchar *repo_ver = nonnull(repo_pkg.version);
                    if (repo_ver[0] != '\0' && g_strcmp0(inst_ver, repo_ver) != 0) {
                        PkInfoEnum severity = PK_INFO_ENUM_NORMAL;
                        const gchar *impact = nonnull(repo_pkg.impact);
                        if (g_strcmp0(impact, "reboot") == 0 ||
                            g_strcmp0(impact, "service_restart") == 0) {
                            severity = PK_INFO_ENUM_IMPORTANT;
                        }
                        const gchar *repo = nonnull(repo_pkg.repository);
                        g_autofree gchar *pkg_id = pk_package_id_build(
                            nonnull(repo_pkg.name),
                            repo_ver,
                            nonnull(repo_pkg.arch),
                            repo[0] != '\0' ? repo : "flmp"
                        );
                        pk_backend_job_package(job, severity, pkg_id, nonnull(repo_pkg.description));
                    }
                }
                fmpm_pkg_list_free(single);
            }
            fmpm_pkg_list_free(inst_list);
        }
    }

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
                                      "Offline update failed: %s", nonnull(fmpm_client_last_error(priv->client)));
        } else {
            check_and_emit_restart(job);
        }
    } else {
        pk_backend_job_error_code(job, PK_ERROR_ENUM_NOT_SUPPORTED,
                                  "No staged offline update plan; use fmpm upgrade to stage updates");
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
