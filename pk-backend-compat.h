/*
 * Out-of-tree compatibility header for PackageKit 1.x backend plugins.
 *
 * PackageKit installs <packagekit-glib2/packagekit.h> for public enums and
 * helpers, while <pk-backend.h> and <pk-backend-job.h> are internal daemon
 * headers normally only present inside the PackageKit source tree.
 */
#ifndef PK_BACKEND_COMPAT_H
#define PK_BACKEND_COMPAT_H

#include <glib.h>
#include <packagekit-glib2/packagekit.h>

#if defined(__has_include)
#  if __has_include(<pk-backend.h>) && __has_include(<pk-backend-job.h>)
#    include <pk-backend.h>
#    include <pk-backend-job.h>
#    define PK_BACKEND_COMPAT_HAVE_SYSTEM_HEADERS 1
#  endif
#endif

#ifndef PK_BACKEND_COMPAT_HAVE_SYSTEM_HEADERS

G_BEGIN_DECLS

typedef struct _PkBackend    PkBackend;
typedef struct _PkBackendJob PkBackendJob;

typedef void (*PkBackendJobThreadFunc)(PkBackendJob *job,
                                       GVariant     *params,
                                       gpointer      user_data);

gboolean pk_backend_job_thread_create(PkBackendJob          *job,
                                      PkBackendJobThreadFunc func,
                                      gpointer               user_data,
                                      GDestroyNotify         destroy_func);

void pk_backend_job_set_status(PkBackendJob *job,
                               PkStatusEnum  status);

void pk_backend_job_error_code(PkBackendJob *job,
                               PkErrorEnum   error_code,
                               const gchar  *format,
                               ...) G_GNUC_PRINTF(3, 4);

void pk_backend_job_package(PkBackendJob *job,
                            PkInfoEnum    info,
                            const gchar  *package_id,
                            const gchar  *summary);

void pk_backend_job_details(PkBackendJob *job,
                            const gchar  *package_id,
                            const gchar  *summary,
                            const gchar  *license,
                            PkGroupEnum   group,
                            const gchar  *description,
                            const gchar  *url,
                            gulong        size);

void pk_backend_job_repo_detail(PkBackendJob *job,
                                const gchar  *repo_id,
                                const gchar  *description,
                                gboolean      enabled);

void pk_backend_job_require_restart(PkBackendJob  *job,
                                    PkRestartEnum  restart,
                                    const gchar   *package_id);

G_END_DECLS

#endif /* !PK_BACKEND_COMPAT_HAVE_SYSTEM_HEADERS */
#endif /* PK_BACKEND_COMPAT_H */
