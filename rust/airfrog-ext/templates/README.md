# {{name}}

See https://github.com/piersfinlayson/airfrog-extensions/blob/main/DEVELOPING.md to develop the extension.

## Build

{{build}}
## Package

Requires wamrc. See https://github.com/piersfinlayson/airfrog-v2/blob/main/rust/airfrog-ext/README.md.

```
airfrog-ext package
```

This creates {{name}}-{{version}}.afx.

## Install

```
airfrog extension install --file {{name}}-{{version}}.afx
```

An .afx file can only be installed over serial or the Airfrog Access Point started with the recovery button.

## Publish

See https://github.com/piersfinlayson/airfrog-extensions/blob/main/CONTRIBUTIONS.md.
