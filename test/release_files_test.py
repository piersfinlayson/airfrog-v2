"""Tests of ci/release-files.py with airfrog-site's test models
(`ci/schema.py --test`), on stand-in builds in build/<app>/<model>/ of a
temporary directory: the release files' names of a model whose name has a
space, commission.json's commit from the build, release files from a signed
app, and the failures for a build of another target or another model.

Usage: python test/release_files_test.py
  SITE  airfrog-site (default: beside this repository)

Run with ESP-IDF's environment exported, as ci/release-files.py requires.
"""
import importlib.util
import json
import os
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SITE = os.environ.get('SITE', os.path.join(ROOT, '..', 'airfrog-site'))

spec = importlib.util.spec_from_file_location('release_files', os.path.join(ROOT, 'ci', 'release-files.py'))
release_files = importlib.util.module_from_spec(spec)
spec.loader.exec_module(release_files)


def test_model(key):
    out = subprocess.run([sys.executable, os.path.join(SITE, 'ci', 'schema.py'), '--test', 'model', key],
                         capture_output=True, text=True, check=True).stdout
    return json.loads(out)

failures = 0


def check(ok, what):
    global failures
    if not ok:
        failures += 1
    print('%s %s' % ('ok  ' if ok else 'FAIL', what))


def image(size, model=0):
    """An ESP-IDF image header followed by size bytes, with model at
    IMAGE_MODEL_OFFSET."""
    data = bytearray(b'\xe9\x01\x02\x20' + bytes(size + 12))
    struct.pack_into('<H', data, release_files.awp().IMAGE_MODEL_OFFSET, model)
    return bytes(data)


def build(top, app, key, target, data):
    """A stand-in build of app for model key in top/build/<app>/<key>/."""
    directory = os.path.join(top, 'build', app, key)
    os.makedirs(os.path.join(directory, 'bootloader'))
    desc = {'project_version': '0.2.0', 'target': target, 'app_bin': app + '.bin'}
    with open(os.path.join(directory, 'project_description.json'), 'w') as f:
        json.dump(desc, f)
    with open(os.path.join(directory, app + '.bin'), 'wb') as f:
        f.write(data)
    with open(os.path.join(directory, 'bootloader', 'bootloader.bin'), 'wb') as f:
        f.write(image(1000))
    os.makedirs(os.path.join(directory, 'esp-idf', 'main'))
    with open(os.path.join(directory, 'esp-idf', 'main', 'airfrog_commit.h'), 'w') as f:
        f.write('#define AIRFROG_COMMIT "%s"\n' % COMMIT)
    return directory


# The stand-in builds' commit ID, which isn't this repository's.
COMMIT = '1a2b3c4'


def fails(argv):
    try:
        release_files.main(argv)
    except SystemExit as e:
        return e.code
    return None


with tempfile.TemporaryDirectory() as top:
    v = test_model('mini-v2')
    app = build(top, 'airfrog', v['key'], v['target'], image(4000, v['value']))
    factory = build(top, 'factory', v['key'], v['target'], image(2000))
    out = os.path.join(top, 'release')
    release_files.main(['--test', v['key'], app, factory, out])
    names = sorted(os.listdir(out))
    check(names == ['airfrog-mini-v2.bin', 'airfrog-mini-v2.factory', 'airfrog-mini-v2.factory.bin'],
          "a name with a space: the release files' names have its key, airfrog-mini-v2 (%s)" % names)
    files = os.path.join(out, 'airfrog-mini-v2.factory')
    commission = json.load(open(os.path.join(files, 'commission.json')))
    check(commission['model'] == 'mini-v2' and os.path.isfile(os.path.join(files, 'airfrog-mini-v2.bin')),
          "its factory files' app and commission.json's model (%s)" % commission['model'])
    check(commission.get('commit') == COMMIT,
          "commission.json's commit is the build's, not git's (%s)" % commission.get('commit'))

    # --app: a signed file in place of the build's app, in both app files,
    # commission.json and the merged image.
    signed = os.path.join(top, 'signed.bin')
    app_data = image(4000, v['value'])
    with open(signed, 'wb') as f:
        f.write(app_data + b'AFSG' + bytes(74))
    out = os.path.join(top, 'signed')
    release_files.main(['--test', '--app', signed, v['key'], app, factory, out])
    data = open(signed, 'rb').read()
    files = os.path.join(out, 'airfrog-mini-v2.factory')
    entry = json.load(open(os.path.join(files, 'commission.json')))['files'][-1]
    merged = open(os.path.join(out, 'airfrog-mini-v2.factory.bin'), 'rb').read()
    check(open(os.path.join(out, 'airfrog-mini-v2.bin'), 'rb').read() == data
          and open(os.path.join(files, 'airfrog-mini-v2.bin'), 'rb').read() == data
          and entry['size'] == len(data) and entry['sha256'] == release_files.sha256(data)
          and merged[entry['offset']:] == data,
          '--app: the signed file is both app files, commission.json\'s and the merged image\'s app')

    pro = test_model('pro-v2')
    error = fails(['--test', pro['key'], app, factory, os.path.join(top, 'pro')])
    check(error is not None and 'esp32c3, not esp32s3' in error,
          'builds for another target fail (%s)' % error)
    other = build(top, 'airfrog', 'other', v['target'], image(4000, pro['value']))
    error = fails(['--test', v['key'], other, factory, os.path.join(top, 'other')])
    check(error is not None and "doesn't contain model %d" % v['value'] in error,
          'an app of another model fails (%s)' % error)

sys.exit(1 if failures else 0)
