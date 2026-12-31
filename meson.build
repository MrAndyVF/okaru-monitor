# okaru-monitor: el monitor del sistema de OKARU. Se compila contra el núcleo instalado (paquete okaru-core).
project('okaru-monitor', 'cpp',
  version: files('VERSION'),
  meson_version: '>=1.1',
  default_options: ['cpp_std=c++23', 'cpp_extensions=false', 'warning_level=0', 'b_ndebug=if-release'],
)

# El núcleo y sus bibliotecas son privados (/usr/lib/okaru): se enlazan con su ruta en el binario.
okaru_core = dependency('okaru-core')
_okaru_libdir = get_option('prefix') / get_option('libdir') / 'okaru'
_deps = [okaru_core, dependency('tomlplusplus')]
_inc = include_directories('src')
_args = ['-Wall', '-Wextra', '-Wno-missing-field-initializers', '-Wpedantic', '-Wconversion', '-Wshadow']

_processes = files('src/apps/monitor/processes.cpp')

executable('okaru-monitor',
  sources: files('src/apps/monitor/main.cpp', 'src/apps/monitor/monitor_window.cpp') + _processes,
  include_directories: _inc,
  dependencies: _deps,
  cpp_args: _args,
  install_rpath: _okaru_libdir,
  install: true,
)

# Sus textos, que el núcleo busca en /usr/share/okaru/apps/monitor/translations.
install_subdir('apps/monitor/translations', install_dir: get_option('datadir') / 'okaru' / 'apps' / 'monitor')
install_data('assets/dev.okaru.Monitor.desktop', install_dir: get_option('datadir') / 'applications')

if get_option('tests').allowed()
  test('okaru_monitor_processes', executable('okaru_monitor_processes_test',
    sources: files('tests/okaru_monitor_processes_test.cpp') + _processes,
    include_directories: _inc,
    dependencies: _deps,
    build_rpath: _okaru_libdir,
    override_options: ['b_ndebug=false'],
  ))
endif
