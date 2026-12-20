# Dear ImGui core, built as a static library for QEMU's -display imgui.
#
# Only the core is built here.  The SDL2 and OpenGL3 backends are compiled
# by ui/imgui/imgui-backends.cc, because the OpenGL backend has to use
# QEMU's epoxy loader rather than ImGui's bundled one, and the SDL2 backend
# needs QEMU's SDL2 dependency.  Both directories are exported as system
# include paths so QEMU's warning flags do not apply to ImGui's own code.
project('imgui', 'cpp',
        version: '1.92.9b-docking',
        license: 'MIT',
        default_options: ['cpp_std=c++17', 'warning_level=0'])

imgui_inc = include_directories('.', 'backends', is_system: true)

imgui_lib = static_library('imgui',
  'imgui.cpp',
  'imgui_demo.cpp',
  'imgui_draw.cpp',
  'imgui_tables.cpp',
  'imgui_widgets.cpp',
  cpp_args: ['-DIMGUI_DISABLE_OBSOLETE_FUNCTIONS', '-w'],
  include_directories: imgui_inc,
  pic: true)

imgui_dep = declare_dependency(
  compile_args: ['-DIMGUI_DISABLE_OBSOLETE_FUNCTIONS'],
  include_directories: imgui_inc,
  link_with: imgui_lib)
