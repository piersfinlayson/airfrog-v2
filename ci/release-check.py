"""Fail when the factory app's or the bootloader's sources have changed since
MODEL's last published release and its version isn't higher.

The sources of each are read from its build:
- the files compiled into the object files the linker used
- those object files' components' Kconfig, linker fragment and manifest files
- the files CMake reads, and the sdkconfig defaults files
- the partition table
- ci/esp-idf-version and esp-idf/patches
- the component manager's lock file, for the factory app
- the pin file, ci/NAME-commit or ci/NAME-version, of source fetched into
  build/NAME

The last release is the highest version in RELEASES. Its factory.bin and
bootloader.bin each contain their commit, which git compares with the commit in
the same image of FACTORY_BUILD.
The version file, apps/factory/version, and the bootloader's version line,
CONFIG_BOOTLOADER_PROJECT_VER, aren't changes on their own. With no release
published the check passes.

Usage: python ci/release-check.py MODEL FACTORY_BUILD RELEASES
  MODEL          the model's key in airfrog-site's schema.toml, for example mini
  FACTORY_BUILD  the factory app's build, build/factory/MODEL
  RELEASES       the factory files directory of every release, with * for the
                 version: urls.toml's FIRMWARE_FACTORY_FILES
"""
import glob
import importlib.util
import json
import os
import re
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# esp_app_desc_t and esp_bootloader_desc_t follow the image header and the first
# segment's header.
DESC_OFFSET = 32
APP_DESC_MAGIC = 0xABCD5432
APP_VERSION_OFFSET = DESC_OFFSET + 16
APP_VERSION_LEN = 32
BOOTLOADER_DESC_MAGIC = 80
BOOTLOADER_VERSION_OFFSET = DESC_OFFSET + 4
BOOTLOADER_VERSION_LINE = 'CONFIG_BOOTLOADER_PROJECT_VER='
# Configuration files ESP-IDF reads from a component's directory.
COMPONENT_FILES = ('Kconfig', 'Kconfig.projbuild', 'idf_component.yml', 'linker.lf')


class CheckError(Exception):
    pass


def awp():
    """awp.py, airfrog-site's schema.toml's constants."""
    spec = importlib.util.spec_from_file_location('awp', os.path.join(ROOT, 'ci', 'awp.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def read(path):
    with open(path, 'rb') as f:
        return f.read()


def image_commit(data, offset, constants):
    """The commit at offset in an image, or '' when it doesn't contain one."""
    match = re.fullmatch(rb'([0-9a-f]{4,})\0*', data[offset:offset + constants.IMAGE_COMMIT_LEN])
    return match.group(1).decode() if match else ''


def factory_image(path):
    """The version, as three numbers, and the commit of the factory app at path.
    The commit is '' when the image doesn't contain one."""
    data = read(path)
    constants = awp()
    if len(data) < constants.IMAGE_COMMIT_OFFSET + constants.IMAGE_COMMIT_LEN or \
            struct.unpack_from('<I', data, DESC_OFFSET)[0] != APP_DESC_MAGIC:
        raise CheckError('%s isn\'t an ESP-IDF app image' % path)
    text = data[APP_VERSION_OFFSET:APP_VERSION_OFFSET + APP_VERSION_LEN].split(b'\0')[0].decode('ascii', 'replace')
    match = re.fullmatch(r'(\d+)\.(\d+)\.(\d+)', text)
    if not match:
        raise CheckError('%s has the version %s, which isn\'t MAJOR.MINOR.PATCH' % (path, text))
    return tuple(int(n) for n in match.groups()), image_commit(data, constants.IMAGE_COMMIT_OFFSET, constants)


def bootloader_image(path):
    """The version and the commit of the bootloader at path. The commit is ''
    when the image doesn't contain one."""
    data = read(path)
    constants = awp()
    if len(data) < constants.BOOTLOADER_COMMIT_OFFSET + constants.IMAGE_COMMIT_LEN or \
            data[DESC_OFFSET] != BOOTLOADER_DESC_MAGIC:
        raise CheckError('%s isn\'t an ESP-IDF bootloader image' % path)
    return (struct.unpack_from('<I', data, BOOTLOADER_VERSION_OFFSET)[0],
            image_commit(data, constants.BOOTLOADER_COMMIT_OFFSET, constants))


def last_release(releases):
    """The directory of the highest version in releases, or None."""
    before, after = releases.rstrip('/').split('*')
    found = []
    for path in glob.glob(releases.rstrip('/')):
        match = re.fullmatch(r'(\d+)\.(\d+)\.(\d+)', path[len(before):len(path) - len(after)])
        if match:
            found.append((tuple(int(n) for n in match.groups()), path))
    return max(found)[1] if found else None


def git(root, *args):
    return subprocess.run(['git', '-C', root, *args], capture_output=True, text=True, check=True).stdout


def resolve(root, commit):
    """commit's full ID, or None when it isn't in the repository."""
    result = subprocess.run(['git', '-C', root, 'rev-parse', '--verify', '--quiet', commit + '^{commit}'],
                            capture_output=True, text=True)
    return result.stdout.strip() if result.returncode == 0 else None


def under(path, directory):
    return path == directory or path.startswith(directory + os.sep)


class Build:
    """One ESP-IDF build directory: the app's or the bootloader's."""

    def __init__(self, directory):
        self.directory = os.path.realpath(directory)
        with open(os.path.join(self.directory, 'project_description.json')) as f:
            self.desc = json.load(f)
        self.project = os.path.realpath(self.desc['project_path'])
        self.idf = os.path.realpath(self.desc['idf_path'])
        self.toolchain = os.path.dirname(os.path.dirname(os.path.realpath(self.desc['c_compiler'])))
        self.components = {name: os.path.realpath(c['dir'])
                           for name, c in self.desc['build_component_info'].items() if name}

    def path(self, name):
        return os.path.realpath(os.path.join(self.directory, name))

    def ninja(self, *args):
        with open(os.path.join(self.directory, 'CMakeCache.txt')) as f:
            make = re.search(r'^CMAKE_MAKE_PROGRAM:[A-Z]+=(.*)$', f.read(), re.M).group(1)
        return subprocess.run([make, '-C', self.directory, '-t', *args], capture_output=True, text=True,
                              check=True).stdout

    def cmake_inputs(self):
        """The files CMake read to configure the build."""
        inputs = []
        for line in self.ninja('query', 'build.ninja').splitlines():
            if line.startswith('  outputs:'):
                break
            if line.startswith('    '):
                inputs.append(self.path(line.strip().lstrip('| ')))
        return inputs

    def dependencies(self):
        """Each object file's path in the build, and the files compiled into
        it."""
        objects = {}
        current = None
        for line in self.ninja('deps').splitlines():
            if line.startswith('    '):
                objects[current].append(self.path(line.strip()))
            elif ': #deps' in line:
                current = line.split(': #deps')[0]
                objects[current] = []
        return objects

    def linked(self):
        """(component, object file name) for each object file the linker took
        from a component's library."""
        members = set()
        with open(os.path.join(self.directory, self.desc['app_elf'][:-len('.elf')] + '.map')) as f:
            if not f.readline().startswith('Archive member included'):
                raise CheckError('%s\'s map file doesn\'t start with the archive members' % self.directory)
            for line in f:
                match = re.match(r'(\S+)\.a\(([^)]+)\)', line)
                if match:
                    members.add((os.path.basename(match.group(1))[len('lib'):], match.group(2)))
                elif line.strip() and not line[0].isspace():
                    break
        return members


class Sources:
    """The files in the repository at root that a part is built from."""

    def __init__(self, root):
        self.root = root
        self.files = set()
        self.directories = set()
        # Sources compiled but not linked.
        self.unused = set()

    def relative(self, path):
        return os.path.relpath(path, self.root).replace(os.sep, '/')

    def add(self, path):
        self.files.add(self.relative(path))

    def contains(self, name):
        return name in self.files or (name not in self.unused
                                      and any(name.startswith(d + '/') for d in self.directories))

    def add_compiled(self, build, top):
        """The sources of the object files linked in build, part of the build
        at top."""
        objects = build.dependencies()
        linked, unlinked = set(), set()
        members = build.linked()
        used = set()
        for name, files in objects.items():
            match = re.match(r'esp-idf/([^/]+)/CMakeFiles/__idf_\1\.dir/', name)
            member = (match.group(1), os.path.basename(name)) if match else None
            (linked if member in members else unlinked).update(files)
            if member in members:
                used.add(member)
        for component, member in sorted(members):
            directory = build.components.get(component)
            if directory and not under(directory, build.idf):
                if (component, member) not in used:
                    raise CheckError('The sources of %s in %s aren\'t in ninja\'s dependencies'
                                     % (member, component))
                if under(directory, self.root) and not under(directory, os.path.join(build.project,
                                                                                    'managed_components')):
                    self.directories.add(self.relative(directory))
        for path in linked:
            if under(path, build.idf) or under(path, build.toolchain) or under(path, top) \
                    or under(path, os.path.join(build.project, 'managed_components')):
                # Pinned by ci/esp-idf-version or the lock file, or generated
                # in the build.
                continue
            fetched = os.path.join(self.root, 'build')
            if under(path, fetched):
                self.add_pin(os.path.relpath(path, fetched).split(os.sep)[0])
            elif under(path, self.root):
                self.add(path)
            else:
                raise CheckError('%s is compiled into %s and is outside %s, so git can\'t compare it'
                                 % (path, build.desc['project_name'], self.root))
        self.unused.update(self.relative(p) for p in unlinked - linked if under(p, self.root))

    def add_pin(self, name):
        pins = [os.path.join(self.root, 'ci', name + suffix) for suffix in ('-commit', '-version')]
        found = [p for p in pins if os.path.isfile(p)]
        if not found:
            raise CheckError('build/%s is compiled into the image and neither ci/%s-commit nor ci/%s-version '
                             'identifies its source' % (name, name, name))
        for path in found:
            self.add(path)

    def add_configured(self, paths, top):
        for path in paths:
            if under(path, self.root) and not under(path, os.path.join(self.root, 'build')) and not under(path, top) \
                    and 'managed_components' not in path.split(os.sep):
                self.add(path)


def sources(root, factory_build, model):
    """The Sources of the factory app and of the bootloader in root, from the
    factory app's build."""
    app = Build(factory_build)
    boot = Build(os.path.join(factory_build, 'bootloader'))
    top = app.directory
    defaults = [os.path.realpath(p) for p in app.desc['config_defaults'].split(';') if p]
    with open(os.path.join(top, 'config', 'sdkconfig.json')) as f:
        table = json.load(f)['PARTITION_TABLE_CUSTOM_FILENAME']
    common = defaults + [os.path.join(app.project, table), os.path.join(app.project, 'sdkconfig.model.' + model),
                         os.path.join(root, 'ci', 'esp-idf-version')]

    factory, bootloader = Sources(root), Sources(root)
    for part, build in ((factory, app), (bootloader, boot)):
        part.add_compiled(build, top)
        part.add_configured(build.cmake_inputs(), top)
        for directory in build.components.values():
            if under(directory, root) and 'managed_components' not in directory.split(os.sep):
                for name in COMPONENT_FILES:
                    part.add(os.path.join(directory, name))
        for path in common:
            part.add(os.path.realpath(path))
        part.directories.add('esp-idf/patches')
    # The bootloader is configured by the app's project.
    component_lists = {os.path.join(d, 'CMakeLists.txt') for d in app.components.values()}
    bootloader.add_configured([p for p in app.cmake_inputs() if p not in component_lists], top)
    factory.add(os.path.join(app.project, 'dependencies.lock.' + app.desc['target']))
    version_file = factory.relative(os.path.join(app.project, 'version'))
    for part in (factory, bootloader):
        part.files.discard(version_file)
    config = {factory.relative(p) for p in defaults}
    return factory, bootloader, config


def without_version_line(root, commit, name):
    result = subprocess.run(['git', '-C', root, 'show', '%s:%s' % (commit, name)], capture_output=True, text=True)
    if result.returncode != 0:
        return None
    return [line for line in result.stdout.splitlines() if not line.startswith(BOOTLOADER_VERSION_LINE)]


def changed(root, old, new, config):
    """The files that differ between commits old and new."""
    names = git(root, 'diff', '--name-only', '--no-renames', '-z', old, new).split('\0')
    return [name for name in names if name and not (
        name in config and without_version_line(root, old, name) == without_version_line(root, new, name))]


def released_commit(root, path, what, commit):
    """The full ID of commit, the one in the last release's image at path."""
    if not commit:
        raise CheckError('The last release\'s %s, %s, doesn\'t contain its commit, so its sources can\'t '
                         'be compared' % (what, path))
    full = resolve(root, commit)
    if full is None:
        raise CheckError('The last release\'s %s, %s, was built from commit %s, which isn\'t in %s'
                         % (what, path, commit, root))
    return full


def built_commit(root, path, commit):
    """The full ID of commit, the one in the build's image at path."""
    full = resolve(root, commit) if commit else None
    if full is None:
        raise CheckError('%s doesn\'t contain a commit in %s. Build the factory app again' % (path, root))
    return full


def check(root, model, factory_build, releases):
    """A message for each failure, none when the release can be published."""
    root = os.path.realpath(root)
    last = last_release(releases)
    if last is None:
        return []
    last_app = os.path.join(last, 'factory.bin')
    last_boot = os.path.join(last, 'bootloader.bin')
    last_app_version, last_app_commit = factory_image(last_app)
    last_boot_version, last_boot_commit = bootloader_image(last_boot)
    old_app = released_commit(root, last_app, 'factory app', last_app_commit)
    old_boot = released_commit(root, last_boot, 'bootloader', last_boot_commit)

    with open(os.path.join(factory_build, 'project_description.json')) as f:
        app_bin = os.path.join(factory_build, json.load(f)['app_bin'])
    boot_bin = os.path.join(factory_build, 'bootloader', 'bootloader.bin')
    app_version, app_commit = factory_image(app_bin)
    boot_version, boot_commit = bootloader_image(boot_bin)
    new_app = built_commit(root, app_bin, app_commit)
    new_boot = built_commit(root, boot_bin, boot_commit)

    factory, bootloader, config = sources(root, factory_build, model)
    failures = []
    parts = (
        ('factory app', factory, old_app, new_app, last_app_commit, app_version, last_app_version, '%d.%d.%d',
         'apps/factory/version'),
        ('bootloader', bootloader, old_boot, new_boot, last_boot_commit, (boot_version,), (last_boot_version,), '%d',
         'CONFIG_BOOTLOADER_PROJECT_VER in apps/factory/sdkconfig.defaults'),
    )
    for what, part, old, new, last_commit, now, before, form, where in parts:
        found = [name for name in changed(root, old, new, config) if part.contains(name)]
        if found and now <= before:
            failures.append('The %s\'s sources have changed since the last release, version %s at commit %s, and '
                            'its version, %s in %s, isn\'t higher:\n  %s'
                            % (what, form % before, last_commit, form % now, where, '\n  '.join(found)))
    return failures


def main(argv):
    if len(argv) != 3:
        sys.exit('Usage: python ci/release-check.py MODEL FACTORY_BUILD RELEASES')
    model, factory_build, releases = argv
    try:
        failures = check(ROOT, model, factory_build, releases)
    except CheckError as e:
        sys.exit(str(e))
    if failures:
        sys.exit('\n'.join(failures))


if __name__ == '__main__':
    main(sys.argv[1:])
