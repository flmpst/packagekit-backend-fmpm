project('packagekit-backend-fmpm', 'c',
  version: '2.0.0',
  default_options: ['c_std=gnu11', 'warning_level=2']
)

glib_dep = dependency('glib-2.0')
pk_dep   = dependency('packagekit-glib2')
fmpm_dep = dependency('fmpm')

pk_plugindir = pk_dep.get_variable(pkgconfig: 'plugindir', default_value: '/usr/lib/packagekit-backend')

shared_module('pk_backend_fmpm',
  'pk-backend-fmpm.c',
  dependencies: [glib_dep, pk_dep, fmpm_dep],
  name_prefix: 'lib',
  install: true,
  install_dir: pk_plugindir
)
