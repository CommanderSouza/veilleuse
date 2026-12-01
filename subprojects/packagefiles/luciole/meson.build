project('luciole-ui', 'c', 'cpp', meson_version: '>=1.3', default_options: ['cpp_std=c++23'])

# Build the shared toolkit and Luciole's small, independent event-loop and palette modules.
subdir('lib')

veilleuse_ui_dep = declare_dependency(
  dependencies: [noctalia_ui_dep, dependency('tomlplusplus', version: '>=3.4')],
  include_directories: include_directories('src'),
  sources: files(
    'src/app/main_loop.cpp',
    'src/app/palette_watcher.cpp',
    'src/event_loop/glib_poll_source.cpp',
    'src/fs/directory_watch.cpp',
    'src/fs/xdg_dirs.cpp',
    'src/ui/palette_file.cpp',
  ),
)

luciole_fonts = {}
foreach name : ['noctalia-tabler.ttf', 'tabler.json', 'tabler-icons-license.txt']
  luciole_fonts += {name: files('lib/assets/fonts' / name)[0]}
endforeach
luciole_license = files('LICENSE')[0]
