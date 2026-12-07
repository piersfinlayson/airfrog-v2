"""Write a model's release files, from its builds of the Airfrog firmware and
of the factory app, into a directory. MODEL is the model's key in
airfrog-site's schema.toml, for example mini:

  airfrog-MODEL.bin          the app, installed over WiFi
  airfrog-MODEL.factory.bin  the factory files merged into one image,
                               written at 0x0
  airfrog-MODEL.factory/     the factory files:
    bootloader.bin       the factory app's project's, at 0x0
    partition-table.bin  partitions.csv's, with the factory partition, at 0x8000
    otadata.bin          selecting ota_0, marked valid, at 0xd000
    factory.bin          the factory app, at factory
    airfrog-MODEL.bin  the app, at ota_0
    commission.json      the version, the firmware's commit ID unless it is
                         empty, and each file's offset, size and SHA-256

urls.toml in airfrog-site defines these names as FIRMWARE_UPDATE_IMAGE,
FIRMWARE_FACTORY_IMAGE and FIRMWARE_FACTORY_FILES.

Fails when a build isn't for the model's ESP-IDF target, or the app
doesn't contain its model's number at IMAGE_MODEL_OFFSET.

Usage: python ci/release-files.py [--test] [--app FILE] MODEL BUILD_DIR FACTORY_BUILD_DIR OUT_DIR
  --test  MODEL is a test model of airfrog-site's tests/fixtures/models.toml too
  --app   the app's file in place of BUILD_DIR's, for example its signed file
  SITE    airfrog-site (default: beside this repository)

Run with ESP-IDF's environment exported, for gen_esp32part.py and esptool.
"""
import hashlib
import importlib.util
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SITE = os.environ.get('SITE', os.path.join(ROOT, '..', 'airfrog-site'))
FLASH_SIZE = 4 << 20
OTADATA_SECTOR = 0x1000
# esp_ota_select_entry_t's ota_state for an app confirmed as working.
OTA_IMG_VALID = 2


def otadata():
    """Two otadata sectors. The first selects ota_0 (sequence 1) as valid.
    The CRC is of the sequence number, as ESP-IDF's otatool.py computes it."""
    seq = struct.pack('<I', 1)
    entry = seq + b'\xff' * 20 + struct.pack('<II', OTA_IMG_VALID,
                                             zlib.crc32(seq, 0xFFFFFFFF))
    return entry + b'\xff' * (2 * OTADATA_SECTOR - len(entry))


def partitions(csv):
    """name: (offset, size) for each partition in a partitions.csv."""
    table = {}
    for line in open(csv):
        line = line.split('#')[0].strip()
        if line:
            name, _, _, offset, size = [f.strip() for f in line.split(',')[:5]]
            table[name] = (int(offset, 0), int(size, 0))
    return table


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def awp():
    """awp.py, airfrog-site's schema.toml's constants."""
    spec = importlib.util.spec_from_file_location('awp', os.path.join(ROOT, 'ci', 'awp.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def model(key, test=False):
    """The model with key key, from airfrog-site's schema.toml and its test
    models when test is true."""
    out = subprocess.run([sys.executable, os.path.join(SITE, 'ci', 'schema.py'), *(['--test'] if test else []),
                          'model', key],
                         capture_output=True, text=True, check=True).stdout
    return json.loads(out)


def build_commit(build):
    """The commit ID the build's firmware contains, from its airfrog_commit.h."""
    header = os.path.join(build, 'esp-idf', 'main', 'airfrog_commit.h')
    if not os.path.isfile(header):
        sys.exit('%s is missing. Build the firmware again.' % header)
    with open(header) as f:
        return re.search(r'AIRFROG_COMMIT "([^"]*)"', f.read()).group(1)


def main(argv):
    test = argv[:1] == ['--test']
    argv = argv[1:] if test else argv
    app_file = None
    if argv[:1] == ['--app']:
        app_file, argv = argv[1], argv[2:]
    key, build, factory_build, out = argv
    built = model(key, test)
    target = built['target']
    desc = json.load(open(os.path.join(build, 'project_description.json')))
    factory_desc = json.load(open(os.path.join(factory_build, 'project_description.json')))
    for directory, d in ((build, desc), (factory_build, factory_desc)):
        if d['target'] != target:
            sys.exit('%s is for %s, not %s' % (directory, d['target'], target))
    version = desc['project_version']
    csv = os.path.join(ROOT, 'partitions.csv')
    table = partitions(csv)
    name = 'airfrog-%s' % built['key']
    app_name = name + '.bin'
    app_file = app_file or os.path.join(build, desc['app_bin'])
    app_data = open(app_file, 'rb').read()
    offset = awp().IMAGE_MODEL_OFFSET
    if struct.unpack_from('<H', app_data, offset)[0] != built['value']:
        sys.exit('%s doesn\'t contain model %d at %d' % (app_file, built['value'], offset))
    factory = os.path.join(out, name + '.factory')
    os.makedirs(factory, exist_ok=True)

    subprocess.run([sys.executable, os.path.join(os.environ['IDF_PATH'], 'components',
                    'partition_table', 'gen_esp32part.py'), '--quiet',
                    '--flash-size', '4MB', csv,
                    os.path.join(factory, 'partition-table.bin')], check=True)
    shutil.copy(os.path.join(factory_build, 'bootloader', 'bootloader.bin'), factory)
    shutil.copy(os.path.join(factory_build, factory_desc['app_bin']),
                os.path.join(factory, 'factory.bin'))
    shutil.copy(app_file, os.path.join(factory, app_name))
    shutil.copy(app_file, os.path.join(out, app_name))
    open(os.path.join(factory, 'otadata.bin'), 'wb').write(otadata())

    parts = [(0, 'bootloader.bin'), (0x8000, 'partition-table.bin'),
             (table['otadata'][0], 'otadata.bin'), (table['factory'][0], 'factory.bin'),
             (table['ota_0'][0], app_name)]
    files = []
    for offset, file in parts:
        data = open(os.path.join(factory, file), 'rb').read()
        files.append({'offset': offset, 'file': file, 'size': len(data),
                      'sha256': sha256(data)})
    if files[-2]['size'] > table['factory'][1]:
        sys.exit('factory.bin is larger than factory')
    if files[-1]['size'] > table['ota_0'][1]:
        sys.exit('%s is larger than ota_0' % app_name)

    args = []
    for offset, file in parts:
        args += ['0x%x' % offset, os.path.join(factory, file)]
    subprocess.run([sys.executable, '-m', 'esptool', '--chip', target, 'merge-bin',
                    '--flash-mode', 'keep', '--flash-freq', 'keep', '--flash-size', 'keep',
                    '-o', os.path.join(out, name + '.factory.bin')] + args, check=True,
                   stdout=subprocess.DEVNULL)
    commission = {'version': version}
    commit = build_commit(build)
    if commit:
        commission['commit'] = commit
    commission.update({
        'model': built['key'],
        'flash_size': FLASH_SIZE,
        'files': files,
    })
    with open(os.path.join(factory, 'commission.json'), 'w') as f:
        json.dump(commission, f, indent=2)
        f.write('\n')


if __name__ == '__main__':
    main(sys.argv[1:])
