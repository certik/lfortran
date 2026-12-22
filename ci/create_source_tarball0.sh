#!/usr/bin/env bash

set -ex

dest="$1"
cmake -E make_directory $dest

# Copy Directories:
cmake -E copy_directory src $dest/src
cmake -E copy_directory share $dest/share
cmake -E copy_directory cmake $dest/cmake
cmake -E copy_directory examples $dest/examples
cmake -E copy_directory doc/man $dest/doc/man
# tests/asr/check_docs.py reads the ASR node documentation, so the
# tarball has to carry it for `ctest` to be able to run that test.
cmake -E copy_directory doc/src/asr $dest/doc/src/asr
cmake -E copy_directory tests/asr $dest/tests/asr
# test_lfortran pins the launch geometry, arrays the launches overwrite,
# and optional-view contiguity of these tests; its interactive stdin cases run
# runtime_input_records.f90.
cmake -E make_directory $dest/integration_tests
cmake -E copy integration_tests/gpu_metal_485.f90 \
    integration_tests/gpu_metal_490.f90 integration_tests/gpu_metal_491.f90 \
    integration_tests/gpu_metal_527.f90 \
    integration_tests/gpu_integer_powers_01.f90 \
    integration_tests/gpu_dp4a_idiom_01.f90 \
    integration_tests/gpu_guard_fold_01.f90 \
    integration_tests/gpu_guard_fold_02.f90 \
    integration_tests/gpu_inline_loop_calls_01.f90 \
    integration_tests/gpu_lanes_columns_02.f90 \
    integration_tests/gpu_lanes_parts_01.f90 \
    integration_tests/gpu_private_reduction_02.f90 \
    integration_tests/gpu_optional_launch_04.f90 \
    integration_tests/gpu_optional_launch_05.f90 \
    integration_tests/gpu_scalar_reduction_actual_01.f90 \
    integration_tests/gpu_private_reduction_01.f90 \
    integration_tests/gpu_reduction_overwrite_01.f90 \
    integration_tests/gpu_tile_high_bounds_i4.f90 \
    integration_tests/gpu_tile_high_bounds_i8.f90 \
    integration_tests/gpu_workspace_guard_01.f90 \
    integration_tests/gpu_workspace_guard_02.f90 \
    integration_tests/gpu_workspace_guard_03.f90 \
    integration_tests/runtime_input_records.f90 \
    $dest/integration_tests
# test_scoped_attribute_roundtrip regenerates these kernels and links their
# separately compiled pending operations.
cmake -E copy integration_tests/noalias_dummy_06.f90 \
    integration_tests/noalias_dummy_06_pending.f90 \
    integration_tests/dead_array_store_03.f90 \
    integration_tests/dead_array_store_03_pending.f90 \
    $dest/integration_tests
# test_warning_controls_output checks the warning of the GPU passes with it.
cmake -E copy integration_tests/gpu_metal_291.f90 $dest/integration_tests

# Copy Files:
cmake -E copy CMakeLists.txt README.md LICENSE version $dest

# Runtime trait CTests need these drivers and their Fortran/C fixtures,
# not the whole integration test suite.
cmake -E make_directory $dest/integration_tests
cmake -E copy \
    integration_tests/traits_runtime_separate_01.py \
    integration_tests/traits_runtime_separate_01*.f90 \
    integration_tests/traits_runtime_owning_separate_01*.f90 \
    integration_tests/traits_runtime_pointer_separate_01*.f90 \
    integration_tests/traits_receiver_intent_separate_01*.f90 \
    integration_tests/traits_runtime_owning_failure_01.py \
    integration_tests/traits_runtime_owning_failure_01.f90 \
    integration_tests/traits_runtime_owning_failure_01.c \
    integration_tests/traits_runtime_result_02.py \
    integration_tests/traits_runtime_result_02.f90 \
    integration_tests/traits_runtime_factory_01.py \
    integration_tests/traits_runtime_factory_01*.f90 \
    integration_tests/traits_runtime_05*.f90 \
    integration_tests/traits_runtime_combination_01*.f90 \
    integration_tests/traits_runtime_inspection_separate_01*.f90 \
    integration_tests/traits_runtime_generic_01*.f90 \
    integration_tests/traits_runtime_numeric_separate_01.py \
    integration_tests/traits_runtime_numeric_separate_01*.f90 \
    integration_tests/traits_runtime_numeric_separate_02*.f90 \
    integration_tests/traits_runtime_character_separate_01*.f90 \
    integration_tests/traits_protocol_separate_01*.f90 \
    integration_tests/traits_runtime_inspection_state_01.f90 \
    integration_tests/traits_runtime_07*.f90 \
    integration_tests/traits_paper_functional.py \
    integration_tests/traits_paper_separate.py \
    integration_tests/traits_generic_type_private.py \
    integration_tests/traits_generic_type_04*.f90 \
    integration_tests/traits_type_adoption.py \
    integration_tests/traits_type_adoption_02*.f90 \
    integration_tests/traits_type_adoption_04*.f90 \
    integration_tests/traits_paper_printy.py \
    integration_tests/traits_paper_printy.f90 \
    integration_tests/traits_intrinsic_02*.f90 \
    integration_tests/traits_paper_manual_values.f90 \
    integration_tests/traits_paper_inline.py \
    integration_tests/traits_paper_inline_*.f90 \
    $dest/integration_tests
cmake -E copy_directory integration_tests/traits_paper_functional \
    $dest/integration_tests/traits_paper_functional
cmake -E copy_directory integration_tests/traits_paper_dynamic \
    $dest/integration_tests/traits_paper_dynamic
cmake -E copy_directory integration_tests/traits_paper_type_adoption \
    $dest/integration_tests/traits_paper_type_adoption
cmake -E copy_directory integration_tests/traits_paper_inline \
    $dest/integration_tests/traits_paper_inline
cmake -E copy_directory integration_tests/traits_paper_static \
    $dest/integration_tests/traits_paper_static
cmake -E copy_directory integration_tests/traits_paper_protocols \
    $dest/integration_tests/traits_paper_protocols
cmake -E copy_directory integration_tests/traits_paper_associated \
    $dest/integration_tests/traits_paper_associated
# Python byte-code caches (__pycache__/*.pyc) are written into src/ when
# build0.sh runs the code generators. They are not sources and depend on the
# Python version, so leave them out of the tarball. (Python, not `find`: on
# Windows `find` is FIND.EXE.)
"${PYTHON:-python}" -c 'import pathlib, shutil, sys; [shutil.rmtree(p) for p in list(pathlib.Path(sys.argv[1]).rglob("__pycache__"))]' "$dest"

# Create the tarball
cmake -E make_directory dist
cmake -E tar cfz dist/$dest.tar.gz $dest
cmake -E remove_directory $dest
