#############################################################################
#
# Copyright (C) 2019 Collabora Ltd
#
# Permission is hereby granted, free of charge, to any person obtaining a
# copy of this software and associated documentation files (the "Software"),
# to deal in the Software without restriction, including without limitation
# the rights to use, copy, modify, merge, publish, distribute, sublicense,
# and/or sell copies of the Software, and to permit persons to whom the
# Software is furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included
# in all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
# OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
# THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
# OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
# ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
# OTHER DEALINGS IN THE SOFTWARE.
#

check_dep = dependency('check')

libvrtest_sources = [
   'testvirgl.c',
   'testvirgl.h',
   'testvirgl_encode.c',
   'testvirgl_encode.h',
]

libvrtest_depends = [
   libvirgl_dep,
   gallium_dep,
   check_dep,
]

if with_tracing == 'percetto'
   libvrtest_depends += [percetto_dep]
endif

libvrtest = static_library(
   'vrtest',
   libvrtest_sources,
   dependencies : libvrtest_depends
)

tests = [
   ['test_virgl_init', 'test_virgl_init.c'],
   ['test_virgl_fence', 'test_virgl_fence.c'],
   ['test_virgl_resource', 'test_virgl_resource.c'],
   ['test_virgl_transfer', 'test_virgl_transfer.c'],
   ['test_virgl_cmd', 'test_virgl_cmd.c'],
   ['test_virgl_strbuf', 'test_virgl_strbuf.c']
]

fuzzy_tests = [
   ['test_fuzzer_formats', 'test_fuzzer_formats.c'],
]

test_depends = [
   libvirglrenderer_dep,
   check_dep,
]

if with_tracing == 'percetto'
   test_depends += [percetto_dep]
endif

foreach t : tests
   test_virgl = executable(t[0], t[1], link_with: libvrtest,
                           dependencies : test_depends)
   test(t[0], test_virgl)
endforeach

# For some unknown reason running this test in paralel with the others
# breaks some tests, so run it sequentially until we figure out what
# goes wrong
test_virgl_gbm_resources = executable(
   'test_virgl_gbm_resources',
   'test_virgl_gbm_resources.c',
   link_with: libvrtest,
   dependencies : test_depends)

test('test_virgl_gbm_resources', test_virgl_gbm_resources, is_parallel : false)

fuzzytest_depends = [
   libvirglrenderer_dep,
   epoxy_dep,
]

if with_tracing == 'percetto'
   fuzzytest_depends += [percetto_dep]
endif

foreach t : fuzzy_tests
   test_virgl_fuzzy = executable(t[0], t[1], link_with: libvrtest,
                                 dependencies : fuzzytest_depends)
   test(t[0], test_virgl)
endforeach


if with_valgrind
   valgrind = find_program('valgrind')
   surpression_path = join_paths(meson.current_source_dir(), 'valgrind.suppressions')
   args = ['--leak-check=full', '--quiet', '--error-exitcode=3',
           '--suppressions='+ surpression_path]
   foreach t : tests
      test('valgrind-' + t[0],
           valgrind,
           args : args + [join_paths(meson.current_build_dir(), t[0])],
           timeout : 1800)
   endforeach
endif

if with_fuzzer
   subdir('fuzzer')
endif

if with_neptune
   neptune_test_depends = [
      libvirglrenderer_dep,
      # npt_library.h, for a test which stands in for the back end
      dependency('directx-native-headers',
                 fallback : ['directx-native', 'directx_native_headers_dep']),
   ]

   neptune_test_inc = include_directories('../src')

   neptune_tests = [
      ['test_neptune_init', 'test_neptune_init.c'],
      ['test_neptune_async_create', 'test_neptune_async_create.c'],
      ['test_neptune_ring_submit', 'test_neptune_ring_submit.c'],
      ['test_neptune_stream_output', 'test_neptune_stream_output.c'],
      ['test_neptune_required_args', 'test_neptune_required_args.c'],
      ['test_neptune_slot_types', 'test_neptune_slot_types.c'],
      ['test_neptune_resource_update', 'test_neptune_resource_update.c'],
      ['test_neptune_cpu_descriptors', 'test_neptune_cpu_descriptors.c'],
      ['test_neptune_scanout_bit', 'test_neptune_scanout_bit.c'],
      ['test_neptune_null_out', 'test_neptune_null_out.c'],
   ]

   # Neptune init forks the render server, so point at the in-tree
   # binary instead of the install-prefix path baked into config.h.  A
   # same-process render server (render-server-mode=thread) builds none.
   neptune_test_env = environment()
   if with_render_server == 'process'
      neptune_test_env.set('RENDER_SERVER_EXEC_PATH',
                           virgl_render_server.full_path())
   endif

   # The tests' stand-in COM objects keep their methods in vtables of
   # void *, as the COM ABI lays them out; ISO C has no conversion from a
   # function pointer to void *, which GCC's -Wpedantic (an error here)
   # reports.
   neptune_test_args = cc.get_supported_arguments('-Wno-pedantic')

   # A D3D11 back end standing in for dxvk, for the capset tests.
   npt_stub_d3d11 = shared_module('npt_stub_d3d11', 'npt_stub_d3d11.c',
      include_directories : neptune_test_inc,
      c_args : neptune_test_args,
      dependencies : [
         libvirglrenderer_dep.partial_dependency(compile_args : true,
                                                 includes : true),
         neptune_test_depends[1],
      ])
   neptune_test_args += '-DNPT_STUB_D3D11_PATH="@0@"'.format(
      npt_stub_d3d11.full_path())

   foreach t : neptune_tests
      exe = executable(t[0], t[1],
                       include_directories : neptune_test_inc,
                       c_args : neptune_test_args,
                       dependencies : neptune_test_depends)
      test(t[0], exe, env : neptune_test_env, depends : npt_stub_d3d11)
   endforeach
endif
