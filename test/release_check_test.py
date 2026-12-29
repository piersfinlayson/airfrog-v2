"""Tests of ci/release-check.py in a temporary git repository, with stand-in
builds of the factory app and its bootloader and a stand-in ninja that prints
their dependencies: no release, nothing changed, changes to the factory app,
the bootloader and what both are built from, with and without a higher
version, and a last release whose commit git can't compare.

Usage: python test/release_check_test.py
  SITE  airfrog-site (default: beside this repository)
"""
import importlib.util
import json
import os
import shutil
import struct
import subprocess
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

spec = importlib.util.spec_from_file_location('release_check', os.path.join(ROOT, 'ci', 'release-check.py'))
release_check = importlib.util.module_from_spec(spec)
spec.loader.exec_module(release_check)
awp = release_check.awp()

failures = 0


def check(ok, what):
    global failures
    if not ok:
        failures += 1
    print('%s %s' % ('ok  ' if ok else 'FAIL', what))


def write(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'wb' if isinstance(data, bytes) else 'w') as f:
        f.write(data)


def factory_image(version, commit):
    data = bytearray(awp.IMAGE_COMMIT_OFFSET + awp.IMAGE_COMMIT_LEN)
    struct.pack_into('<I', data, 32, 0xABCD5432)
    data[48:48 + len(version)] = version.encode()
    data[awp.IMAGE_COMMIT_OFFSET:awp.IMAGE_COMMIT_OFFSET + len(commit)] = commit.encode()
    return bytes(data)


def bootloader_image(version, commit):
    data = bytearray(awp.BOOTLOADER_COMMIT_OFFSET + awp.IMAGE_COMMIT_LEN)
    data[32] = 80
    struct.pack_into('<I', data, 36, version)
    data[awp.BOOTLOADER_COMMIT_OFFSET:awp.BOOTLOADER_COMMIT_OFFSET + len(commit)] = commit.encode()
    return bytes(data)


DEFAULTS = 'CONFIG_BOOTLOADER_PROJECT_VER=%d\nCONFIG_EXAMPLE=%s\n'

FILES = {
    'ci/esp-idf-version': 'v1\n',
    'ci/library-version': '1\n',
    'esp-idf/patches/one.patch': 'one\n',
    'docs/protocol.md': 'text\n',
    'apps/airfrog/main/main.c': 'main\n',
    'apps/factory/version': '0.2.0\n',
    'apps/factory/CMakeLists.txt': 'project\n',
    'apps/factory/sdkconfig.defaults': DEFAULTS % (2, 'y'),
    'apps/factory/sdkconfig.model.mini': 'model\n',
    'apps/factory/partitions.csv': 'table\n',
    'apps/factory/dependencies.lock.chip': 'lock\n',
    'apps/factory/main/CMakeLists.txt': 'component\n',
    'apps/factory/main/factory.c': 'factory\n',
    'components/shared/CMakeLists.txt': 'component\n',
    'components/shared/Kconfig': 'menu\n',
    'components/shared/shared.c': 'shared\n',
    'components/shared/shared.h': 'header\n',
    'components/shared/unlinked.c': 'unlinked\n',
    'components/hook/CMakeLists.txt': 'component\n',
    'components/hook/hook.c': 'hook\n',
}


class Repository:
    def __init__(self, top):
        self.top = os.path.realpath(top)
        self.root = os.path.join(self.top, 'repository')
        self.build = os.path.join(self.root, 'build', 'factory', 'mini')
        self.releases = os.path.join(self.top, 'images', 'v*', 'files')
        for name, text in FILES.items():
            write(os.path.join(self.root, name), text)
        write(os.path.join(self.root, '.gitignore'), 'build/\n')
        self.git('init', '-q')
        self.base = self.commit()

    def git(self, *args):
        env = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
        env.update(GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM='1')
        return subprocess.run(['git', '-C', self.root, '-c', 'user.name=test', '-c', 'user.email=test@invalid',
                               *args], env=env, capture_output=True, text=True, check=True).stdout.strip()

    def commit(self):
        self.git('add', '-A')
        self.git('commit', '-q', '--allow-empty', '-m', 'test')
        return self.git('rev-parse', '--short', 'HEAD')

    def change(self, files):
        """A commit on the first one with files written."""
        self.git('reset', '-q', '--hard', self.base)
        for name, text in files.items():
            write(os.path.join(self.root, name), text)
        return self.commit()

    def path(self, name):
        return os.path.join(self.root, name)

    def stand_in(self, directory, project, components, objects, inputs):
        """A stand-in build of one image. objects maps (component, source) to
        the other files compiled into the object file, and whether the linker
        used it."""
        ninja = os.path.join(self.top, 'ninja')
        write(ninja, '#!/bin/sh\ncat "$2/$4.txt"\n')
        os.chmod(ninja, 0o755)
        write(os.path.join(directory, 'CMakeCache.txt'), 'CMAKE_MAKE_PROGRAM:FILEPATH=%s\n' % ninja)
        desc = {'project_path': self.path('apps/factory'), 'project_name': project, 'app_elf': project + '.elf',
                'app_bin': project + '.bin', 'target': 'chip', 'idf_path': os.path.join(self.top, 'idf'),
                'c_compiler': os.path.join(self.top, 'toolchain', 'bin', 'gcc'),
                'config_defaults': self.path('apps/factory/sdkconfig.defaults'),
                'build_component_info': {name: {'dir': self.path(path)} for name, path in components.items()}}
        write(os.path.join(directory, 'project_description.json'), json.dumps(desc))
        write(os.path.join(directory, 'query.txt'),
              'build.ninja:\n  input: RERUN_CMAKE\n'
              + ''.join('    | %s\n' % self.path(name) for name in inputs) + '  outputs:\n    other\n')
        deps = ''
        members = ''
        for (component, source), (included, used) in objects.items():
            object_name = os.path.basename(source) + '.obj'
            deps += 'esp-idf/%s/CMakeFiles/__idf_%s.dir/%s: #deps 1, deps mtime 1 (VALID)\n' % (
                component, component, object_name)
            deps += ''.join('    %s\n' % self.path(name) for name in [source, *included]) + '\n'
            if used:
                members += 'esp-idf/%s/lib%s.a(%s)\n                              main.o (symbol)\n' % (
                    component, component, object_name)
        write(os.path.join(directory, 'deps.txt'), deps)
        write(os.path.join(directory, project + '.map'),
              'Archive member included to satisfy reference by file (symbol)\n\n' + members
              + '\nDiscarded input sections\n')

    def builds(self, commit, version='0.2.0', bootloader=2, factory_inputs=(), bootloader_commit=None):
        shutil.rmtree(self.build, ignore_errors=True)
        components = {'main': 'apps/factory/main', 'shared': 'components/shared'}
        lists = ['apps/factory/CMakeLists.txt', 'apps/factory/version']
        self.stand_in(self.build, 'factory', components, {
            ('main', 'apps/factory/main/factory.c'): (['components/shared/shared.h'], True),
            ('shared', 'components/shared/shared.c'): ([], True),
            ('shared', 'components/shared/unlinked.c'): ([], False),
        }, lists + ['apps/factory/main/CMakeLists.txt', 'components/shared/CMakeLists.txt', *factory_inputs])
        boot = os.path.join(self.build, 'bootloader')
        self.stand_in(boot, 'bootloader', {'hook': 'components/hook'}, {
            ('hook', 'components/hook/hook.c'): (['components/shared/shared.h'], True),
        }, ['components/hook/CMakeLists.txt'])
        write(os.path.join(self.build, 'config', 'sdkconfig.json'),
              json.dumps({'PARTITION_TABLE_CUSTOM_FILENAME': 'partitions.csv'}))
        write(os.path.join(self.build, 'factory.bin'), factory_image(version, commit))
        write(os.path.join(boot, 'bootloader.bin'),
              bootloader_image(bootloader, commit if bootloader_commit is None else bootloader_commit))

    def release(self, version, commit, bootloader=2, bootloader_commit=None):
        directory = self.releases.replace('*', version)
        write(os.path.join(directory, 'factory.bin'), factory_image(version, commit))
        write(os.path.join(directory, 'bootloader.bin'),
              bootloader_image(bootloader, commit if bootloader_commit is None else bootloader_commit))

    def check(self):
        return release_check.check(self.root, 'mini', self.build, self.releases)

    def failed(self):
        """Which of the two the check fails, and its messages."""
        messages = self.check()
        parts = [part for part in ('factory app', 'bootloader')
                 if any(m.startswith('The %s\'s' % part) for m in messages)]
        return parts, '\n'.join(messages)


def error(repository):
    try:
        repository.check()
    except release_check.CheckError as e:
        return str(e)
    return None


def change(repository, what, files, fail, bumped=None, **builds):
    """Writes files in a commit and checks that the parts in fail fail, with the
    files in the messages, and pass with a higher version."""
    commit = repository.change(files)
    repository.builds(commit, **builds)
    parts, messages = repository.failed()
    check(parts == fail and (not fail or all(name in messages for name in files)), what)
    if fail:
        higher = {}
        if 'factory app' in fail:
            higher['version'] = '0.2.1'
        if 'bootloader' in fail:
            higher['bootloader'] = 3
        repository.builds(commit, **{**builds, **higher})
        check(not repository.check(), '%s, with a higher version' % what)


with tempfile.TemporaryDirectory() as top:
    r = Repository(top)
    r.builds(r.base)
    check(r.check() == [], 'no release')

    r.release('0.1.0', 'f' * 7)
    r.release('0.2.0', r.base)
    check(r.check() == [], 'nothing changed')
    change(r, 'the main firmware and a document changed',
           {'apps/airfrog/main/main.c': 'changed\n', 'docs/protocol.md': 'changed\n'}, [])
    change(r, 'a source compiled but not linked changed', {'components/shared/unlinked.c': 'changed\n'}, [])
    change(r, 'the version file changed', {'apps/factory/version': '0.3.0\n'}, [], version='0.3.0')
    change(r, 'the bootloader\'s version line changed',
           {'apps/factory/sdkconfig.defaults': DEFAULTS % (3, 'y')}, [], bootloader=3)

    change(r, 'the factory app changed', {'apps/factory/main/factory.c': 'changed\n'}, ['factory app'])
    change(r, 'the bootloader changed', {'components/hook/hook.c': 'changed\n'}, ['bootloader'])
    both = ['factory app', 'bootloader']
    change(r, 'a shared component\'s header changed', {'components/shared/shared.h': 'changed\n'}, both)
    change(r, 'a shared component\'s Kconfig changed', {'components/shared/Kconfig': 'changed\n'},
           ['factory app'])
    change(r, 'the sdkconfig defaults changed', {'apps/factory/sdkconfig.defaults': DEFAULTS % (2, 'n')}, both)
    change(r, 'the partition table changed', {'apps/factory/partitions.csv': 'changed\n'}, both)
    change(r, 'the model\'s sdkconfig changed', {'apps/factory/sdkconfig.model.mini': 'changed\n'}, both)
    change(r, 'the ESP-IDF version changed', {'ci/esp-idf-version': 'v2\n'}, both)
    change(r, 'an ESP-IDF patch added', {'esp-idf/patches/two.patch': 'two\n'}, both)
    change(r, 'the component manager\'s lock file changed',
           {'apps/factory/dependencies.lock.chip': 'changed\n'}, ['factory app'])

    # A component the builds didn't have when the release was published.
    commit = r.change({'components/added/added.c': 'added\n'})
    r.builds(commit)
    with open(os.path.join(r.build, 'deps.txt'), 'a') as f:
        f.write('esp-idf/added/CMakeFiles/__idf_added.dir/added.c.obj: #deps 1, deps mtime 1 (VALID)\n'
                '    %s\n' % r.path('components/added/added.c'))
    with open(os.path.join(r.build, 'factory.map')) as f:
        text = f.read()
    write(os.path.join(r.build, 'factory.map'),
          text.replace('\n\n', '\n\nesp-idf/added/libadded.a(added.c.obj)\n', 1))
    path = os.path.join(r.build, 'project_description.json')
    with open(path) as f:
        desc = json.load(f)
    desc['build_component_info']['added'] = {'dir': r.path('components/added')}
    write(path, json.dumps(desc))
    parts, messages = r.failed()
    check(parts == ['factory app'] and 'components/added/added.c' in messages, 'a component added')

    commit = r.change({'ci/library-version': '2\n'})
    r.builds(commit)
    with open(os.path.join(r.build, 'deps.txt')) as f:
        text = f.read()
    write(os.path.join(r.build, 'deps.txt'),
          text.replace('shared.c\n', 'shared.c\n    %s\n' % r.path('build/library/library.c')))
    parts, messages = r.failed()
    check(parts == ['factory app'] and 'ci/library-version' in messages, 'fetched source\'s pin changed')

    r.builds(r.change({}))
    with open(os.path.join(r.build, 'deps.txt')) as f:
        text = f.read()
    write(os.path.join(r.build, 'deps.txt'),
          text.replace('shared.c\n', 'shared.c\n    %s\n' % os.path.join(r.top, 'outside.c')))
    check('outside.c' in (error(r) or ''), 'a source outside the repository')

    # A release whose bootloader and factory app were built from different
    # commits.
    commit = r.change({'components/hook/hook.c': 'changed\n'})
    r.builds(commit)
    r.release('0.2.0', commit, bootloader_commit=r.base)
    parts, messages = r.failed()
    check(parts == ['bootloader'] and 'at commit %s' % r.base in messages,
          'the bootloader is compared from its own released commit')
    r.release('0.2.0', r.base, bootloader_commit=commit)
    parts, messages = r.failed()
    check(parts == [], 'a bootloader unchanged since its own released commit')
    r.release('0.2.0', r.base)

    r.builds(r.base, bootloader_commit='')
    check('bootloader.bin doesn\'t contain a commit' in (error(r) or ''), 'the built bootloader\'s commit is empty')

    r.builds(r.base)
    r.release('0.3.0', r.base, bootloader_commit='e' * 7)
    check('bootloader, ' in (error(r) or '') and 'isn\'t in' in (error(r) or ''),
          'the released bootloader\'s commit is unknown')
    r.release('0.3.0', r.base, bootloader_commit='')
    check('bootloader, ' in (error(r) or '') and 'doesn\'t contain its commit' in (error(r) or ''),
          'the released bootloader\'s commit is empty')
    r.release('0.3.0', 'e' * 7)
    check('isn\'t in' in (error(r) or ''), 'the last release\'s commit is unknown')
    r.release('0.3.0', '')
    check('doesn\'t contain its commit' in (error(r) or ''), 'the last release\'s commit is empty')
    r.release('0.10.0', r.base)
    check(r.check() == [], 'the last release is the highest version')

if failures:
    raise SystemExit('%d failed' % failures)
