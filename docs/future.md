# Possible Future Enhancements

## Firmware size

The Mini image is 1,389,808 bytes of a 1,572,864-byte app partition. The sizes
below are from the Mini linker map of 2 December 2026.

- Gzip the embedded web UI and serve it with `Content-Encoding: gzip`.
  `setup.js` is 126 KB and `index.html` is 30 KB. Gzipped they are 39 KB and
  4 KB.
- Replace the full CA bundle (67 KB) with fewer roots. Extension HTTPS
  requests to hosts outside the remaining roots then fail.
- Cut the ~100 KB of strings: log messages, assert text and the error-name
  table. The options are a lower log level, a lower assertion level and
  turning off `CONFIG_ESP_ERR_TO_NAME_LOOKUP`.
- Build mbedTLS with only what the extension HTTPS client uses. It is built
  with every AES mode, four EC curves, RSA key exchange and the PSA layer.
- Turn off WPA3 SAE (13 KB), OWE and Enterprise. Airfrog then can't join
  networks that require them, and the Airfrog Access Point becomes WPA2 only.
- Turn off IPv6 (17 KB).
- Replace the mDNS component (38 KB) with a responder. Airfrog sets its
  hostname, advertises one service, takes a new name when another device uses
  its hostname, and looks up a hostname for LOOKUP_HOSTNAME.
- Replace ESP-IDF's layered drivers, VFS and stdio with direct register
  access where Airfrog uses a peripheral in one fixed way.

Only the gzip and string sizes are measured savings. The others are the
current size of the code, not what removing it would save.
