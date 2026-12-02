shared_module(
    'compositx',
    ['compositx.c', 'shadow.c'],

    include_directories: [inc, xorg_inc],
    c_args: xorg_c_args,
    dependencies: common_dep,
    link_with: xorg_server,

    install: true,
    install_dir: module_dir / 'extensions',
)
