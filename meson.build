project('packagekit-backend-fmpm', 'c',
  version: '2.0.1',
  default_options: ['c_std=gnu11', 'warning_level=2']
)

cc = meson.get_compiler('c')

glib_dep = dependency('glib-2.0')
pk_dep   = dependency('packagekit-glib2')
fmpm_dep = dependency('fmpm')
dl_dep   = cc.find_library('dl', required: false)

pk_plugindir = pk_dep.get_variable(
  pkgconfig: 'plugindir',
  default_value: get_option('prefix') / get_option('libdir') / 'packagekit-backend'
)

shared_module('pk_backend_fmpm',
  'pk-backend-fmpm.c',
  dependencies: [glib_dep, pk_dep, fmpm_dep, dl_dep],
  c_args: ['-DG_LOG_DOMAIN="PackageKit-FMPM"'],
  name_prefix: 'lib',
  install: true,
  install_dir: pk_plugindir
)
