project('veilleuse', 'c', 'cpp',
  version : '0.4.0',
  meson_version: '>=1.3',
  default_options: ['cpp_std=c++23', 'warning_level=2', 'buildtype=release'],
)

add_project_arguments('-Wno-missing-field-initializers', language: 'cpp')

toolkit = subproject('luciole')
asset_install_dir = get_option('datadir') / 'veilleuse' / 'assets'
subdir('assets/fonts')

app_id = 'local.veilleuse.Viewer'
conf = configuration_data()
conf.set_quoted('VEILLEUSE_VERSION', meson.project_version())
conf.set_quoted('VEILLEUSE_APP_ID', app_id)
conf.set_quoted('VEILLEUSE_INSTALL_ASSETS_DIR', get_option('prefix') / asset_install_dir)
configure_file(output: 'veilleuse_config.h', configuration: conf)

poppler = dependency('poppler-glib', version: '>=24.02')
gio = dependency('gio-2.0')
json = dependency('nlohmann_json')
threads = dependency('threads')
qpdf = dependency('libqpdf')
# libqpdf's pkg-config file advertises -std=c++20, which must not override this
# C++23 project (std::expected and std::print are used throughout).
qpdf_link = meson.get_compiler('cpp').find_library('qpdf', required: true)

pdf_lib = static_library('veilleuse-pdf',
  ['src/pdf_document.cpp', 'src/pdf_worker.cpp', 'src/history.cpp', 'src/pdf_organizer.cpp'],
  dependencies: [poppler, gio, json, threads, qpdf_link],
)
pdf_dep = declare_dependency(
  link_with: pdf_lib,
  include_directories: include_directories('src'),
  dependencies: [poppler, gio, json, threads, qpdf_link],
)

executable('veilleuse',
  [
    'src/main.cpp',
    'src/pdf_cli.cpp',
    'src/clipboard.cpp',
    'src/viewer.cpp',
    'src/viewer_chrome.cpp',
    'src/viewer_files.cpp',
    'src/viewer_pages.cpp',
    'src/viewer_signatures.cpp',
    'src/viewer_text.cpp',
  ],
  dependencies: [
    toolkit.get_variable('veilleuse_ui_dep'),
    pdf_dep,
    dependency('gio-unix-2.0'),
    dependency('libportal'),
  ],
  install: true,
)

install_data('assets/' + app_id + '.desktop', install_dir: get_option('datadir') / 'applications')
install_data('assets/' + app_id + '.svg', install_dir: get_option('datadir') / 'icons/hicolor/scalable/apps')
install_data('LICENSE', toolkit.get_variable('luciole_license'),
  rename: ['LICENSE', 'LICENSE.luciole'],
  install_dir: get_option('datadir') / 'licenses/veilleuse',
)

cairo = dependency('cairo')
test('pdf open, render, find, links and selection', executable('pdf-document-test',
  'tests/pdf_document.cpp',
  dependencies: [pdf_dep, cairo],
))
test('history round-trip and limits', executable('history-test',
  'tests/history.cpp',
  dependencies: [pdf_dep],
))
test('PDF organiser CLI operations', executable('pdf-cli-test',
  ['tests/pdf_cli.cpp', 'src/pdf_cli.cpp'],
  include_directories: include_directories('src'),
  dependencies: [pdf_dep, cairo],
))

# Signature checks need NSS's certutil and poppler's pdfsig to build a signed fixture.
certutil = find_program('certutil', required: false)
pdfsig = find_program('pdfsig', required: false)
if certutil.found() and pdfsig.found()
  test('signature verification', executable('signatures-test',
    'tests/signatures.cpp',
    dependencies: [pdf_dep, cairo],
  ), args: [certutil.full_path(), pdfsig.full_path()], timeout: 60)
endif
