#!/usr/bin/env python3
"""Replicate the pinned Kleaf arm64 common_kernel_protected_module_names rule."""
import ast, pathlib, tarfile
path = pathlib.Path
tree = ast.parse(path('common/bazel/modules_private.bzl').read_text())
lists = {n.targets[0].id: ast.literal_eval(n.value) for n in tree.body if isinstance(n, ast.Assign) and isinstance(n.value, ast.List)}
mods = sum([lists.get(t, []) for t in (
    '_COMMON_GKI_MODULES_LIST',
    '_ARM64_GKI_MODULES_LIST',
    '_KUNIT_FRAMEWORK_MODULES',
    '_KUNIT_COMMON_MODULES_LIST',
    '_KUNIT_CLK_MODULES_LIST',
    '_KUNIT_RUST_MODULES_LIST',
)], [])
with tarfile.open('dist/system_dlkm_staging_archive.tar.gz') as f:
    files = {n.split('/kernel/', 1)[1] for n in f.getnames() if '/kernel/' in n and n.endswith('.ko')}
if not files or files != set(mods):
    raise RuntimeError(files ^ set(mods))
protected = sorted(n.removesuffix('.ko') for n in mods if n not in lists['_COMMON_UNPROTECTED_MODULES_LIST'])
path('out/protected_module_names_list').write_text('\n'.join(protected) + '\n')
print(len(files), 'modules in system_dlkm,', len(mods), 'in GKI+KUnit,', len(protected), 'protected')
