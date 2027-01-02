# Airfrog WebSocket Protocol

Revision 1.

Airfrog connects to another board, the target. Clients use the Airfrog
WebSocket Protocol (AWP) to manage Airfrog and to use the target through
Airfrog's services.

## Connection

- The endpoint is `ws://<host>/api/ws`.
- The client lists the subprotocols it supports in `Sec-WebSocket-Protocol`, and
  Airfrog selects one. The connection fails to open unless the list includes
  `airfrog-v1`.
- `Host`, without its port and ignoring case, must be one of:
  - Airfrog's [hostname in use](#hostname-and-host-aliases)
  - Airfrog's hostname in use with `.local`
  - the address the client connected to
  - one of Airfrog's [host aliases](#hostname-and-host-aliases)
- While AP mode is on, any other `Host` gets a 302 redirect to the Airfrog home
  page at the access point address. Otherwise any other `Host` fails with 421
  (Misdirected Request).
- `Origin` must be absent or `http://` followed by the `Host` value. Any other
  `Origin` fails with 403.
- Every message is a binary WebSocket message.
- Airfrog sends WebSocket pings and responds to the client's pings.

## Fields

- Fields follow each other in the order listed, without padding.
- Multi-byte values are little-endian unless a field states otherwise.
- A variable-length field is a 2-byte length followed by that many bytes.
- A list is a 2-byte count, then that many entries. Each entry is a fixed size,
  or a 2-byte length followed by that many bytes.
- Text is UTF-8.
- A field of size "rest" extends to the end of the message.

## Framing

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | type | Message type |
| 2 | 2 | flags | Bit 0 RESPONSE: the message is a response |
| 4 | 4 | | Reserved. Sent as 0, ignored on receipt |
| 8 | 8 | counter | |
| 16 | 32 | hmac | |
| 48 | rest | payload | |

- Airfrog sets RESPONSE on every response, ERROR included. It is clear on
  requests and on the messages Airfrog sends unsolicited: HELLO over the
  WebSocket, TARGET and EXT_NOTIFY.
- Over the WebSocket each direction has its own counter. The first message in
  each direction has counter 1 and each message after it adds 1.
  [Over serial](#over-serial) counter and hmac are 0 and aren't checked.
- From the client's first message after its [LOGIN](#login) request, and
  Airfrog's first message after its LOGIN response, hmac is
  `HMAC-SHA256(S, direction ‖ bytes 0–15 ‖ payload)`. direction is 0x00 from
  the client and 0x01 from Airfrog.
- Before login, and when Airfrog doesn't have a password, hmac is zero and
  isn't checked.

## Requests and responses

```
   Client                              Airfrog
     |                                    |
     |------- WebSocket connect --------->|  ws://<host>/api/ws
     |<----------- HELLO -----------------|  unsolicited, first message
     |                                    |
     |------------ LOGIN ---------------->|  only when Airfrog has
     |<----------- LOGIN -----------------|  a password
     |                                    |
     |<----------- TARGET ----------------|  unsolicited
     |                ...                 |
     |------------ CLAIM ---------------->|  only for services that
     |<----------- CLAIM -----------------|  require the claim
     |                ...                 |
     |------------ TARGET_CMD ----------->|  a command to a service
     |<----------- TARGET_CMD ------------|
     |                ...                 |
     |<----------- TARGET ----------------|  unsolicited, whenever
     |                                    |  it changes
     |                ...                 |
     |------------ RELEASE -------------->|  ends the claim
     |<----------- RELEASE ---------------|
     |                ...                 |
     |------- WebSocket close ----------->|  also ends the claim
     |                                    |
```

- A client sends a request and waits for its response before sending another.
- A request and its response have the same message type. A request that fails
  receives [ERROR](#error) in place of its response.
- Airfrog sends HELLO, TARGET and EXT_NOTIFY unsolicited.
- A client that stops waiting for a response must close the connection.

## Messages

| Type | Name | Sent by | Description |
|---|---|---|---|
| 0x01 | HELLO | Airfrog | Protocol revision and login parameters |
| 0x02 | LOGIN | Client | Proves the client has Airfrog's password |
| 0x03 | TARGET | Client or Airfrog | The target's identity and the services Airfrog offers |
| 0x04 | ERROR | Airfrog | The response to a failed request |
| 0x05 | IDENTIFY | Client | Causes Airfrog to identify the target immediately, using the checks the client selects |
| 0x10 | AIRFROG_CMD | Client | A command that reads or sets Airfrog's own information and settings |
| 0x20 | CLAIM | Client | Exclusive use of the operations that require the claim |
| 0x21 | RELEASE | Client | Ends the claim |
| 0x22 | TARGET_CMD | Client | A command to one of the target's services |
| 0x30 | EXT_CMD | Client | A command to an extension's WASM module |
| 0x31 | EXT_NOTIFY | Airfrog | A notification from an extension's WASM module |

Payloads not shown below are empty.

### HELLO

Airfrog's first message on every connection.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | revision | The AWP revision Airfrog implements |
| 2 | 2 | flags | Bit 0: set when Airfrog has a password |
| 4 | 4 | max_transfer | The maximum bulk data, in bytes, in one request or response. At least 4,096 |
| 8 | 16 | ns | Airfrog's random number for this connection's login |
| 24 | 16 | salt | The PBKDF2 salt of Airfrog's password |
| 40 | 4 | iterations | Airfrog's PBKDF2 iteration count |
| 44 | 2 | interface | How the client is connected to Airfrog:<ul><li>0 WiFi station (the home network)</li><li>1 serial</li><li>2 access point</li><li>3 access point, during first setup</li><li>4 access point, started with the recovery button</li></ul> |
| 46 | 2 | key_count | Number of release keys in keys |
| 48 | 32 each | keys | The firmware's release keys, which are Ed25519 public keys. The release key is first |
| | variable | manifest_url | Text. The address of the firmware's Airfrog manifest |

ns and salt are zero when Airfrog doesn't have a password. iterations is
Airfrog's count with or without a password.

When Airfrog has a password, the client's first request is LOGIN, except
[SET_PASSWORD](#set_password) over the access point started with the recovery
button.

#### Interfaces

The access point has these states:

- First setup: AP mode started while Airfrog had neither a password nor a
  saved home network. It stays so until SET_WIFI_STA succeeds or AP mode
  ends.
- Started with the recovery button: for 5 minutes after the recovery button
  is held for 3 seconds. A connection over the access point has the rights
  below for those 5 minutes.
- Otherwise the access point.

Airfrog checks the interface at every request. Requests the interface
doesn't allow fail with ERROR NOT_PERMITTED and change nothing:

| Request | WiFi station | Serial | Access point | Access point, first setup | Access point, recovery button |
|---|---|---|---|---|---|
| Install signed firmware, same version or newer | Yes | – | Yes | Yes | Yes |
| Install unsigned or older firmware | No | – | No | No | Yes |
| Install a signed extension | Yes | Yes | Yes | Yes | Yes |
| Install an unsigned extension | No | Yes | No | No | Yes |
| Turn RECOVERY on | No | Yes | No | Yes | Yes |
| SET_WIFI_STA without a password set | Yes | Yes | No | No | No |
| SET_PASSWORD before LOGIN | No | – | No | No | Yes |
| SET_WIFI_AP | No | No | Yes | Yes | Yes |

- "–": not available over serial.
- Every other request is allowed. Turning RECOVERY off, and SET_SETTINGS that
  leaves RECOVERY as it is, are allowed over every interface.
- After the recovery button's 5 minutes, only a connection with an install
  that started during them keeps their rights, and only for that install's
  writes and finish. A firmware update that continues past them ends 10 s
  after its last OTA_BEGIN or OTA_WRITE.

### LOGIN

The client and Airfrog each prove that they have the password without sending
it, and derive the connection's key S.

```
K = PBKDF2-HMAC-SHA256(password, salt, iterations), 32 bytes
S = HMAC-SHA256(K, "session" ‖ ns ‖ nc)
```

The password is its UTF-8 bytes. Each quoted string is its ASCII bytes without
a terminator.

Request:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 16 | nc | The client's random number |
| 16 | 32 | proof | `HMAC-SHA256(K, "login" ‖ ns ‖ nc)` |

Response:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 32 | proof | `HMAC-SHA256(K, "airfrog" ‖ ns ‖ nc)` |

- A client closes the connection when the response's proof doesn't match.
- A wrong proof from the client closes the connection with 4002. Failed logins
  are rate-limited.
- A LOGIN while logins are blocked after a failed login closes the connection
  with 4007, even if its proof is correct. The close reason is the number of
  seconds until logins are accepted again, rounded up, in ASCII decimal, for
  example `30`. This LOGIN doesn't extend the block.
- To try again, a client opens a new connection, which has a new ns.

### TARGET

TARGET reports the target's identity and the services currently available. A
client reads it before sending commands.

Airfrog sends TARGET in response to a TARGET request, and also unsolicited:
- after HELLO, or after the LOGIN response when Airfrog has a password
- on any change to its contents
- before the response to a [RESET](#reset) operation.

A reset caused by PICOBOOT's REBOOT or REBOOT2, or by RBCP_RESET, is a reset
Airfrog detects. TARGET follows when Airfrog detects it.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | state | 0 IDENTIFYING: from a detected target reset, a RESET operation or an IDENTIFY until identification completes. 1 IDENTIFIED |
| 2 | 2 | swd | SWD status. Bitfield, below |
| 4 | 4 | targetid | TARGETID register (designer, part, revision). 0 if not read. On an MCU without TARGETID, for example the STM32F103, the same information from the ROM table in TARGETID's format |
| 8 | 4 | firmware | Firmware ID, below. 0 if none identified |
| 12 | 2 | fw_flags | Bit 0 RUNNING: Airfrog has confirmed the firmware is running |
| 14 | variable | services | The [services](#services) and operations Airfrog supports now, 4 bytes each, below |

services entries, ascending by service then operation:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | service | Service ID |
| 2 | 2 | operation | Operation ID. 0 means every operation of the service |

- If it supports every operation of a service, the service is listed once, with
  operation 0.

swd bits:

| Bit | Name | Set when |
|---|---|---|
| 0 | CHECKED | SWD was tried |
| 1 | RESPONDED | The debug port responded |
| 2 | DEBUG_ENABLED | The memory access port has debug enabled |
| 3 | MEMORY | SWD can access memory |
| 4 | SECURE_STATE | The core has Secure state |
| 5 | SECURE_ACCESS | SWD can make Secure accesses |

Firmware IDs:

| ID | Name | Firmware |
|---|---|---|
| 0 | NONE | None identified |
| 1 | ONE_ROM | One ROM |
| 2 | ONE_ROM_LAB | One ROM Lab |

While IDENTIFYING, swd, targetid and firmware are 0 and services lists only
RESET and GPIO operations.

### IDENTIFY

IDENTIFY causes Airfrog to identify the target immediately, as it does after a
reset. The client must hold [the claim](#claim-and-release).

Request:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | flags | Bit 0 NO_SWD: don't use SWD. Bit 1 NO_FIRMWARE_PROTOCOL: don't use a firmware's own protocol, for example One ROM's ORICP, except to check the listed firmware |
| 2 | 2 | count | Number of firmware IDs |
| 4 | 4 each | firmware | Firmware to check over its own protocol, in order, even if SWD didn't find it. For example, One ROM |

Response:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | count | Number of results, as in the request |
| 2 | 2 each | result | One per listed firmware: 0 not checked because an earlier one matched, 1 matched, 2 no response, 3 a different response |

- With flags 0 and no firmware listed, identification is the same as after a
  reset. Each flag removes one part of it.
- Checks of the listed firmware stop at the first match.
- Detection over the firmware's own protocol overrides detection over SWD. SWD
  only detects the firmware in flash, whereas the protocol detects the running
  firmware.
- Airfrog sends the new TARGET before IDENTIFY's response. TARGET contains the
  outcome, and the results contain the reason a listed firmware wasn't matched.
- A reset Airfrog detects starts automatic identification again, which
  doesn't repeat the listed checks.
- Without the claim: ERROR NOT_CLAIMED.
- A listed firmware without an own-protocol check in Airfrog, or listed
  twice: ERROR OUT_OF_RANGE.
- A wrong length closes the connection with 4000.

### ERROR

ERROR is Airfrog's response to a failed request, in place of the response the
request would have had. A failed LOGIN closes the connection instead.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | code | One of the codes below |
| 2 | rest | detail | Format depends on code |

| Code | Name | Meaning | detail |
|---|---|---|---|
| 1 | BUSY | Another client or an extension holds the claim | Variable text field `extension`: the extension's name when an extension holds the claim, otherwise empty |
| 2 | NOT_CLAIMED | The request requires the claim and this client doesn't hold it | Empty |
| 3 | NOT_OFFERED | The service or operation isn't supported, or is no longer supported during the command. For EXT_CMD, the module hasn't registered a command event handler | Empty |
| 4 | TRANSFER_FAILED | No response from the target, or the operation's timeout_ms expired | Empty |
| 5 | NOT_RUNNING | The extension has no WASM module, or the module isn't running | Empty |
| 6 | MEMORY_FAULT | A memory read or write faulted | Empty |
| 7 | OUT_OF_RANGE | A field value in AIRFROG_CMD, TARGET_CMD or IDENTIFY is out of range, or EXT_CMD's extension isn't installed | Empty |
| 8 | INTERNAL_ERROR | An internal error, for example too little free memory, caused an AIRFROG_CMD, EXT_CMD, TARGET_CMD or IDENTIFY to fail | Empty |
| 9 | UPDATE_IN_PROGRESS | Another connection has an update in progress, or the running firmware is waiting for OTA_CONFIRM. See [Firmware update](#firmware-update) | Empty |
| 10 | INSTALL_IN_PROGRESS | Another connection is installing an extension. See [Extension install](#extension-install) | Empty |
| 11 | EXTENSION_INVALID | Wrong SHA-256, malformed header, extension metadata over 2,048 bytes, or a name that isn't 1 to 32 lowercase letters, digits and hyphens without a hyphen at either end | Empty |
| 12 | EXTENSION_UNSUPPORTED | Built for another model or WAMR version | Empty |
| 13 | NO_SPACE | No free region is large enough for the extension image, 16 extensions are already installed, Airfrog's settings storage is full, or the list ADD_HOST_ALIAS or ADD_AUTHORISED_WEBSITE adds to is full. See [Extensions](#extensions) | Empty |
| 16 | IMAGE_INVALID | The firmware image's size, SHA-256, model or image checks failed. See [Firmware update](#firmware-update) | Empty |
| 17 | RESTARTING | A graceful [RESTART](#restart) is waiting for the claim to be released | Empty |
| 18 | EXISTS | ADD_HOST_ALIAS's or ADD_AUTHORISED_WEBSITE's entry is already in the list | Empty |
| 19 | NO_ENTRY | REMOVE_HOST_ALIAS's or REMOVE_AUTHORISED_WEBSITE's entry isn't in the list | Empty |
| 20 | NOT_PERMITTED | The interface the client is connected over doesn't allow the request. See [Interfaces](#interfaces) | Empty |
| 21 | SIGNATURE_INVALID | The image's signature isn't by one of Airfrog's release keys, or isn't of the image. See [Signatures](#signatures) | Empty |

Clients must ignore any detail they don't recognise. No code's detail ends with
a field of size "rest".

### AIRFROG_CMD

AIRFROG_CMD reads and sets Airfrog's own information and settings. It doesn't
involve the target.

Request:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | command | One of the commands below |
| 2 | rest | fields | The command's request fields |

The response is the command's response fields. A failure is reported with
ERROR. An unknown command or a wrong length closes the connection with 4000.

| Command | Name | Purpose |
|---|---|---|
| 0x01 | GET_HW_INFO | Reads Airfrog's hardware properties |
| 0x02 | GET_FW_INFO | Reads Airfrog's firmware properties |
| 0x03 | GET_WIFI_STA | Reads the WiFi station status |
| 0x04 | GET_WIFI_AP | Reads the WiFi access point status |
| 0x05 | SET_WIFI_STA | Sets the station's network and IPv4 settings, then connects |
| 0x06 | SET_PASSWORD | Sets, changes or removes Airfrog's password |
| 0x07 | GET_HOSTNAME | Reads Airfrog's hostname |
| 0x08 | SET_HOSTNAME | Sets the hostname |
| 0x09 | GET_HOST_ALIASES | Reads Airfrog's host aliases |
| 0x0A | SET_HOST_ALIASES | Replaces all the host aliases |
| 0x0B | GET_PIN_MAP | Reads the active pin map |
| 0x0C | GET_SETTINGS | Reads the settings which take effect immediately, without closing connections |
| 0x0D | SET_SETTINGS | Changes those settings |
| 0x0E | OTA_BEGIN | Starts a firmware update |
| 0x0F | OTA_WRITE | Writes part of the new firmware |
| 0x10 | OTA_FINISH | Checks the new firmware and restarts into it |
| 0x11 | OTA_CONFIRM | Marks the running firmware as working |
| 0x12 | WIFI_SCAN | Starts a scan for WiFi networks and reads the networks found |
| 0x13 | WIFI_AP_STOP | Stops AP mode while it is still on after joining the network |
| 0x14 | RESTART | Restarts Airfrog |
| 0x15 | RESTART_CANCEL | Cancels a graceful restart |
| 0x16 | GET_BOARDS | Reads the boards Airfrog supports |
| 0x17 | GET_EXTENSIONS | Reads the installed extensions, in list order |
| 0x18 | EXT_BEGIN | Starts installing or updating an extension |
| 0x19 | EXT_WRITE | Writes part of the extension image |
| 0x1A | EXT_FINISH | Checks the extension image and installs it |
| 0x1B | EXT_REMOVE | Removes an extension |
| 0x1C | SET_EXTENSIONS | Sets the list order and the Tab checkboxes |
| 0x1D | GET_EXTENSION_METADATA | Reads the extension metadata of an installed extension |
| 0x1E | GET_AUTHORISED_WEBSITES | Reads the authorised websites |
| 0x1F | SET_AUTHORISED_WEBSITES | Replaces all the authorised websites |
| 0x20 | ADD_AUTHORISED_WEBSITE | Adds an authorised website |
| 0x21 | REMOVE_AUTHORISED_WEBSITE | Removes an authorised website |
| 0x22 | ADD_HOST_ALIAS | Adds a host alias |
| 0x23 | REMOVE_HOST_ALIAS | Removes a host alias |
| 0x24 | SET_WIFI_AP | Sets the access point's network name and password |
| 0x25 | GET_STATUS_LED | Reads the status LED override |
| 0x26 | SET_STATUS_LED | Sets or clears the status LED override |
| 0x27 | LOCATE | Starts the locate pattern on the status LED |
| 0x28 | GET_RGB | Reads the current RGB LED colours and boot colours |
| 0x29 | SET_RGB | Sets the RGB LED colours |
| 0x2A | LOOKUP_HOSTNAME | Looks up the address of another device that uses a hostname |

#### GET_HW_INFO

The request has no fields.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | chip | Espressif chip ID, as in the firmware image header: 5 ESP32-C3, 9 ESP32-S3 |
| 2 | 2 | chip_rev | MCU revision: major, minor |
| 4 | 4 | flash | Flash size in bytes |
| 8 | 4 | psram | PSRAM size in bytes. 0 if none |
| 12 | 6 | mac | WiFi MAC address |
| 18 | 2 | model | The Airfrog model's number, which each of its firmware images contains |
| 20 | 16 | serial | Serial number, 16 ASCII characters: `4146` ("AF" in hex), then the factory MAC address in uppercase hex, for example `414624A1B2C3D4E5` |

#### GET_FW_INFO

The request has no fields.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 3 | version | Firmware version: major, minor, patch |
| 3 | 1 | | Reserved, 0 |
| 4 | 2 | bootloader | Bootloader version |
| 6 | 2 | | Reserved, 0 |
| 8 | 3 | wamr | The firmware's WAMR version: major, minor, patch. 0 when the firmware doesn't run WASM modules |
| 11 | 1 | | Reserved, 0 |
| 12 | 32 | sha256 | SHA-256 of the running firmware image, the bytes OTA_BEGIN's sha256 covers. Airfrog reads it once when it starts. 0 if the image couldn't be read |
| 44 | variable | commit | Text. The git commit the firmware was built from, abbreviated, for example `1a2b3c4d`. Empty if none available |
| | 3 | factory_version | The factory app's version: major, minor, patch. 0.0.0 if the factory app is missing, damaged or not Airfrog's |
| | variable | factory_commit | Text. The git commit the factory app was built from, abbreviated. Empty if none available or factory_version is 0.0.0 |
| | variable | bootloader_commit | Text. The git commit the bootloader was built from, abbreviated. Empty if none available |

#### GET_WIFI_STA

The request has no fields.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | state | <ul><li>0 disabled</li><li>1 connecting</li><li>2 connected</li><li>3 failed</li></ul> |
| 2 | 1 | rssi | Signed. Signal strength in dBm. 0 unless connected |
| 3 | 1 | | Reserved, 0 |
| 4 | 4 | ipv4 | IPv4 address, network byte order |
| 8 | 16 | ipv6 | IPv6 link-local address, network byte order. 0 unless connected |
| 24 | 2 | ipv4_mode | <ul><li>0 DHCP</li><li>1 static</li></ul> |
| 26 | 2 | flags | Bit 0 PASSWORD: a WiFi password is saved for the network |
| 28 | 4 | ipv4_netmask | Network byte order |
| 32 | 4 | ipv4_gateway | Network byte order. 0 for none |
| 36 | 4 | ipv4_dns | DNS server, network byte order. 0 for none |
| 40 | 2 | reason | Why the last attempt to join failed. 0 unless state is 3<ul><li>1 network not found</li><li>2 wrong password</li><li>3 other</li></ul> |
| 42 | variable | ssid | Text. The configured network |

- state is 1 from SET_WIFI_STA or a restart until the first attempt to join
  ends, then 3 until Airfrog joins the network. Airfrog keeps trying to join
  while state is 3. Losing a joined network sets state 3.
- In static mode ipv4, ipv4_netmask, ipv4_gateway and ipv4_dns are the saved
  settings. In DHCP mode they are the network's while connected, otherwise 0.
- The response doesn't include the WiFi password.

#### GET_WIFI_AP

The request has no fields.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | state | 0 off, 1 on |
| 2 | 2 | stations | Number of connected stations |
| 4 | 4 | ipv4 | IPv4 address, network byte order. 0 when off |
| 8 | 16 | ipv6 | IPv6 link-local address, network byte order. 0 when off |
| 24 | variable | ssid | Text. The access point's network name |

- The response doesn't include the access point's password.

#### SET_WIFI_AP

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | variable | ssid | Text, 1 to 32 bytes |
| | variable | password | Text, 8 to 63 bytes |

- The response has no fields.
- It fails with ERROR NOT_PERMITTED except over the access point, and with
  ERROR OUT_OF_RANGE for an SSID or password outside these lengths.
- Airfrog saves the settings and sends the response. If AP mode is on,
  Airfrog then closes the connections over the access point with 4006 and
  restarts the access point with the new settings. The access point accepts
  WPA2 and WPA3.
- The defaults are `airfrog-XXXX` and `airfrogx`, where XXXX is the end of the
  access point's MAC address in hex. Erasing Airfrog's settings restores them.

#### SET_WIFI_STA

SET_WIFI_STA sets the network the WiFi station connects to and how the station
obtains its IPv4 address.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | ipv4_mode | 0 DHCP, 1 static |
| 2 | 2 | flags | Bit 0 KEEP_PASSWORD: keep the saved WiFi password, or none if none is saved. password is then empty |
| 4 | 4 | ipv4 | Static address, network byte order. 0 for DHCP |
| 8 | 4 | ipv4_netmask | Network byte order. 0 for DHCP |
| 12 | 4 | ipv4_gateway | Network byte order. 0 for DHCP or none |
| 16 | 4 | ipv4_dns | DNS server, network byte order. 0 for DHCP or none |
| 20 | variable | ssid | Text, 1 to 32 bytes |
| | variable | password | Text, 8 to 63 bytes. Empty for an open network |

- The response has no fields.
- Airfrog saves the settings, sends the response, then connects to the
  network. Every connection closes with 4006.
- A field outside its limits fails with ERROR OUT_OF_RANGE. This includes static
  mode with an address of 0 or a netmask that is 0 or isn't contiguous,
  KEEP_PASSWORD with a password, and a reserved flag being set.
- Without a password set, it fails with ERROR NOT_PERMITTED over the access
  point. See [Interfaces](#interfaces).
- The WiFi password is sent over the network unencrypted.

#### SET_PASSWORD

SET_PASSWORD sets, changes or removes Airfrog's password.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 32 | key | The new password's key K, encrypted if the client is logged in |
| 32 | 16 | salt | Salt for the new key. 0 to remove the password |

- The response has no fields.
- K, the new password's key, is `PBKDF2-HMAC-SHA256(password, salt, HELLO's
  iterations)`, and 0 removes the password.
- A client that has logged in sends `K XOR HMAC-SHA256(S, "password" ‖ salt)`,
  where S is the connection's key from [LOGIN](#login). Otherwise it sends K.
- When Airfrog has a password, SET_PASSWORD requires login, which proves the
  current password, except over the access point started with the recovery
  button. [Over serial](#over-serial) it doesn't require login.
- Airfrog stores the key. The client never sends the password.
- A key sent without login is sufficient to log in. To avoid sending it over
  the network, set the password over serial when commissioning.
- After the response, Airfrog closes every connection with 4003, including
  the one that sent SET_PASSWORD. The next connection logs in with the new
  password.

#### Hostname and host aliases

- The hostname is Airfrog's name on the network. Airfrog sends it to the DHCP
  server and advertises it over mDNS as `<hostname>.local`. The default is the
  Airfrog Access Point's default name, `airfrog-XXXX`.
- The hostname in use differs from the configured hostname when another device
  already uses the configured hostname over mDNS. GET_HOSTNAME returns both.
- Airfrog's `_http._tcp` mDNS service contains the TXT item
  `hostname=<configured hostname>`.
- Host aliases are other names that resolve to Airfrog, for example an entry
  in the router's DNS or a hosts file. Airfrog doesn't advertise them.
- Both are accepted in `Host`. See [Connection](#connection).

#### GET_HOSTNAME

The request has no fields.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | variable | hostname | Text. The hostname in use |
| | variable | configured_hostname | Text |

#### SET_HOSTNAME

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | variable | hostname | Text, 1 to 32 bytes: ASCII letters, digits and hyphens, not starting or ending with a hyphen |

- The response has no fields.
- A hostname outside these rules fails with ERROR OUT_OF_RANGE.
- Airfrog saves the hostname, sends the response, then reconnects to WiFi so
  DHCP and mDNS use the new name. Every connection closes with 4006.

#### LOOKUP_HOSTNAME

The request has SET_HOSTNAME's layout.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 4 | ipv4 | Address of another device that uses the hostname over mDNS, network byte order. 0 if none is found |

- A hostname outside SET_HOSTNAME's rules fails with ERROR OUT_OF_RANGE.

#### GET_HOST_ALIASES

The request has no fields.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | count | Number of aliases, 0 to 4 |
| 2 | list | alias | Text. Repeated count times |

#### SET_HOST_ALIASES

The request fields have GET_HOST_ALIASES's response layout. Each alias is a
DNS name of 1 to 253 bytes: labels of 1 to 63 ASCII letters, digits and
hyphens, separated by dots.

- The response has no fields.
- A count or alias outside these limits fails with ERROR OUT_OF_RANGE.
- The new aliases replace the old ones at once. Connections stay open.

#### ADD_HOST_ALIAS and REMOVE_HOST_ALIAS

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | variable | alias | Text, as in SET_HOST_ALIASES |

- The response has no fields.
- ADD_HOST_ALIAS adds the alias after the others. REMOVE_HOST_ALIAS removes
  it wherever it is listed. Aliases are compared ignoring case.
- An alias outside SET_HOST_ALIASES's rules fails with ERROR OUT_OF_RANGE.
- ADD_HOST_ALIAS fails with ERROR EXISTS when the alias is already in the
  list, then with ERROR NO_SPACE when the list has 4 aliases.
- REMOVE_HOST_ALIAS fails with ERROR NO_ENTRY when the alias isn't in the
  list.
- Connections stay open.

#### Authorised websites

A bridge window is a browser window that a website opens to use Airfrog. It
displays a page from Airfrog. An authorised website connects through it without
a prompt to the user. Airfrog stores the list but doesn't enforce it, and
clients that aren't websites aren't affected.

A website is the address a browser reports for a page, without a path:

- `http://` or `https://`
- a host: a DNS name as in [SET_HOST_ALIASES](#set_host_aliases), an IPv4
  address, or an IPv6 address in brackets in the form a browser uses, with `::`
  replacing the first longest run of zero groups
- optionally `:` and a port, 0 to 65535, other than the scheme's default

A website is at most 267 bytes. Airfrog saves it in lower case and compares
websites ignoring case. The list holds up to 8 websites, starts empty, and is
kept when the password changes. Connections stay open when it changes.

#### GET_AUTHORISED_WEBSITES

The request has no fields.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | count | Number of websites, 0 to 8 |
| 2 | list | website | Text. Repeated count times |

#### SET_AUTHORISED_WEBSITES

The request fields have GET_AUTHORISED_WEBSITES's response layout.

- The response has no fields.
- A count or website outside these limits fails with ERROR OUT_OF_RANGE.
- The new list replaces the old one at once.

#### ADD_AUTHORISED_WEBSITE and REMOVE_AUTHORISED_WEBSITE

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | variable | website | Text |

- The response has no fields.
- ADD_AUTHORISED_WEBSITE adds the website after the others.
  REMOVE_AUTHORISED_WEBSITE removes it wherever it is listed.
- A website outside the rules above fails with ERROR OUT_OF_RANGE.
- ADD_AUTHORISED_WEBSITE fails with ERROR EXISTS when the website is already
  in the list, then with ERROR NO_SPACE when the list has 8 websites.
- REMOVE_AUTHORISED_WEBSITE fails with ERROR NO_ENTRY when the website isn't
  in the list.

#### GET_PIN_MAP

GET_PIN_MAP returns the active [pin map](#pins). The request has no fields.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 4 | board | ID of the board whose pin map is active. 0 for none |
| 4 | 2 | reset_ms | The active pin map's reset timing. 0 for none |
| 6 | 2 | boot_delay_ms | 0 for none |
| 8 | 2 | boot_hold_ms | 0 for none |
| 10 | 2 | count | Number of entries |
| 12 | 24 each | entries | One per pin name, below |

| Entry offset | Size | Field | Description |
|---|---|---|---|
| 0 | 8 | name | Pin map name, for example `RUN` |
| 8 | 8 | pin | Connector name, for example `J1-4` |
| 16 | 2 | role | 0 none, 1 reset, 2 boot |
| 18 | 2 | active_level | For reset and boot: 1 low, 2 high. 0 otherwise |
| 20 | 4 | | Reserved, 0 |

The timings have the meanings of RESET_PINS's fields of the same names.

#### GET_BOARDS

GET_BOARDS lists the boards Airfrog supports. The request has no fields.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | count | Number of boards the firmware supports |
| 2 | list | entries | count entries, below, each after its 2-byte length |

| Entry offset | Size | Field | Description |
|---|---|---|---|
| 0 | 4 | board | Board ID, as in GET_SETTINGS's board |
| 4 | variable | target | Text. The target, for example `One ROM`, `Pico`, `Blue Pill` |
| | variable | name | Text. The board within that target, for example `fire-24-f`. Empty when the target has only one board, for example `Pico` |

#### GET_SETTINGS and SET_SETTINGS

These read and change the settings which take effect immediately, without
closing connections. GET_SETTINGS's request has no fields. Its response and
SET_SETTINGS's request have this layout:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 4 | board | 0 automatic, otherwise the ID of a supported board. See [Pins](#pins) |
| 4 | 2 | boot_window_ms | 0 to 10,000: the boot window length. 0 means no boot window. 0xFFFF automatic: the longest boot window of any supported firmware. Default 0xFFFF |
| 6 | 2 | change_check_ms | Interval between change checks. 0 turns change checks off. Default 1,000 |
| 8 | 2 | flags | Bitfield, below. Default 0 |
| 10 | 2 | boot_window_auto_ms | GET_SETTINGS: the automatic boot window's length. SET_SETTINGS ignores it |
| 12 | 4 | wifi_rescan_s | Interval between rescans, in seconds. 0 turns rescans off, otherwise at least 60. Default 3,600 |
| 16 | 2 | wifi_rescan_db | 1 to 100: the rescan threshold in dB. Airfrog rejoins when another access point of the network is this much stronger. Default 10 |
| 18 | 2 | | Reserved, 0 |

flags bits:

| Bit | Name | Set when |
|---|---|---|
| 0 | RECOVERY | The target can cause Airfrog to reinstall its firmware or erase its settings when Airfrog starts (`recovery-protocol.md`). Default clear |
| 1 | WIFI_POWER_SAVE | ESP-IDF's minimum modem sleep is on. Clear, the default, keeps the radio on for the shortest response times |
| 2 | STATUS_LED_DISABLED | The status LED is disabled. A disabled status LED is off unless overridden. Airfrog may temporarily ignore this setting to display its own status. Default clear |

Other bits are reserved and sent as 0.

- The boot window is the time after Airfrog detects a reset during which it
  drives neither SWD nor I2C. TARGET's state is IDENTIFYING for this time. If
  the boot window is shorter than the target's startup time, Airfrog may try to
  identify the target before it is ready, and identification can fail.
- With board 0, Airfrog detects the board from the target's firmware. It keeps
  that board while the same target responds over SWD, even if it can't read the
  firmware any more, so a client can still reset a hung target.
- A change check is a short periodic check that the target still matches TARGET.
  If it doesn't, identification starts again.
- A rescan is a WiFi scan while Airfrog is joined to its network. When it finds
  an access point of the network at least wifi_rescan_db stronger than the one
  joined, Airfrog leaves the network and rejoins it, using the strongest access
  point. The connection drops for a few seconds. Rescans are skipped while AP
  mode is on and during a firmware update.
- To change one setting, a client must read all of them, change that one and
  send them all back.
- SET_SETTINGS's response has no fields. Settings are saved and take effect at
  once.
- A board ID without a pin map for this Airfrog hardware version, a boot
  window length or rescan setting outside these limits, a reserved flag set,
  or the reserved field not 0, fails with ERROR OUT_OF_RANGE.
- Turning RECOVERY on fails with ERROR NOT_PERMITTED except over serial, the
  access point during first setup and the access point started with the
  recovery button. See [Interfaces](#interfaces).

#### Signatures

OTA_BEGIN and EXT_BEGIN contain the image's signature: minisign's legacy
Ed25519 signature of the image's exact bytes. It is 74 bytes: `Ed`, the 8-byte
key ID, which is the key's first 8 bytes, and the 64-byte Ed25519 signature.
An unsigned image has 74 zero bytes in its place.

- Airfrog selects the release key whose ID is the signature's key ID, and
  checks the signature over the bytes it writes as they arrive.
- A key ID that isn't one of HELLO's keys, or a signature that is neither 74
  zero bytes nor starts with `Ed`, fails BEGIN with ERROR SIGNATURE_INVALID
  over every interface.
- A signature that isn't of the bytes written fails FINISH with ERROR
  SIGNATURE_INVALID, and nothing is installed.
- An unsigned image installs only where [Interfaces](#interfaces) allows it.
  Elsewhere BEGIN fails with ERROR NOT_PERMITTED.

#### Firmware update

A firmware update writes an image to Airfrog's inactive OTA slot and restarts
into it. The image is the application binary that ESP-IDF builds for this model.

```
   Client                              Airfrog
     |                                    |
     |------------ OTA_BEGIN ------------>|  size, SHA-256, signature
     |<----------- OTA_BEGIN -------------|
     |------------ OTA_WRITE ------------>|  repeated, in order
     |<----------- OTA_WRITE -------------|
     |                ...                 |
     |------------ OTA_FINISH ----------->|
     |<----------- OTA_FINISH ------------|  then every connection closes
     |                                    |  and Airfrog restarts
     |                ...                 |
     |------- WebSocket connect --------->|  the new firmware
     |                ...                 |
     |------------ OTA_CONFIRM ---------->|  within 2 minutes
     |<----------- OTA_CONFIRM -----------|
     |                                    |
```

- One connection at a time has an update in progress. The update ends when
  that connection closes, when OTA_FINISH fails or when the connection sends
  OTA_BEGIN again, which starts a new update. An OTA_BEGIN that fails with
  ERROR SIGNATURE_INVALID or NOT_PERMITTED doesn't end it.
- Restarting into the new firmware leaves it waiting for OTA_CONFIRM. Airfrog
  restarts if OTA_CONFIRM doesn't arrive within 2 minutes of starting, and the
  bootloader then returns to the previous firmware.
- After the restart, [GET_FW_INFO](#get_fw_info)'s sha256 is OTA_BEGIN's
  sha256 when the new firmware runs. It differs when the bootloader returned
  to the previous firmware.
- The responses have no fields.

OTA_BEGIN:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 4 | size | Image size in bytes |
| 4 | 32 | sha256 | SHA-256 of the image |
| 36 | 74 | signature | The image's signature, or 74 zero bytes for an unsigned image |

- Airfrog erases the inactive slot as the writes reach each sector.
- A signature Airfrog can't check fails with ERROR SIGNATURE_INVALID. An
  unsigned image fails with ERROR NOT_PERMITTED, except over the access point
  started with the recovery button. See [Signatures](#signatures).
- Another connection with an update in progress, or running firmware waiting
  for OTA_CONFIRM, fails with ERROR UPDATE_IN_PROGRESS.
- While a graceful [RESTART](#restart) waits, OTA_BEGIN fails with ERROR
  RESTARTING.
- A size of 0, or larger than the slot, fails with ERROR OUT_OF_RANGE.

OTA_WRITE:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 4 | offset | Offset of data in the image |
| 4 | rest | data | Image bytes, 1 to HELLO's max_transfer |

- offset must be the end of the last write, or 0 for the first. Any other
  offset, or data past size, fails with ERROR OUT_OF_RANGE and the update
  continues.
- Once the first IMAGE_MODEL_OFFSET + 2 bytes have arrived, Airfrog compares the
  little-endian model number at IMAGE_MODEL_OFFSET with its own model.
  IMAGE_MODEL_OFFSET is defined in airfrog-site's `schema.toml`. If they differ,
  Airfrog writes nothing, fails with ERROR IMAGE_INVALID and ends the update. An
  image that doesn't
  start with an ESP-IDF image header also fails with ERROR IMAGE_INVALID and
  ends the update.
- Airfrog then compares the image's version, its `esp_app_desc_t` version
  `MAJOR.MINOR.PATCH`, with the running firmware's by number. Older firmware
  fails with ERROR NOT_PERMITTED and ends the update, except for an update
  that started over the access point started with the recovery button. A
  version that isn't `MAJOR.MINOR.PATCH` counts as older, and a running version
  that isn't counts as the oldest. The same version installs.
- A failed flash write fails with ERROR INTERNAL_ERROR and ends the update.

OTA_FINISH has no request fields.

- Airfrog checks the SHA-256 of the written data, then the signature, then
  runs ESP-IDF's image checks, which include the image's MCU. A failed check
  fails with ERROR IMAGE_INVALID, or ERROR SIGNATURE_INVALID for the
  signature. An image shorter than IMAGE_MODEL_OFFSET + 2 bytes, which can't
  contain its model number, fails with ERROR IMAGE_INVALID.
- On success Airfrog sets the new firmware as the boot slot, sends the
  response, closes every connection with 1001 and restarts.

OTA_CONFIRM has no request fields. It marks the running firmware as working
and stops the 2-minute restart. It succeeds when the firmware isn't waiting
for it.

OTA_WRITE or OTA_FINISH on a connection without an update in progress closes
the connection with 4000.

#### WIFI_SCAN

WIFI_SCAN starts a scan for WiFi networks, and reads the networks the last
scan found. A client starts a scan, then sends WIFI_SCAN without START until
state isn't 1.

Request:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | flags | Bit 0 START: start a scan, unless one is running |

Response:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | state | 0 no scan since Airfrog started, 1 scanning, 2 done, 3 failed |
| 2 | 2 | count | Number of networks, 0 to 20. 0 unless state is 2 |
| 4 | list | networks | count entries, below, each after its 2-byte length, strongest signal first |

networks entries:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 1 | rssi | Signed. Signal strength in dBm |
| 1 | 1 | security | 0 open, 1 WPA, WPA2 or WPA3 with a password, 2 a network Airfrog can't join, for example WPA2 Enterprise or WEP |
| 2 | 1 | channel | |
| 3 | 1 | | Reserved, 0 |
| 4 | variable | ssid | Text, 1 to 32 bytes |

- A scan takes a few seconds.
- A network without a name isn't listed. A network with several access
  points is listed once, with the strongest signal.
- A scan stops any attempt to join the saved network, which starts again when
  the scan ends.
- While AP mode is on, a scan can briefly disconnect its stations.
- A reserved flag set fails with ERROR OUT_OF_RANGE.

#### WIFI_AP_STOP

In AP mode Airfrog runs its own access point, `airfrog-XXXX`. AP mode is on
while Airfrog doesn't have a network stored, or has failed to join it for 10
minutes, until Airfrog joins. If a station is connected to the access point when
Airfrog joins, AP mode stays on for 2 minutes, so that a page on the access
point can read GET_WIFI_STA and display Airfrog's new address. WIFI_AP_STOP ends
those 2 minutes.

- The request and the response have no fields.
- Airfrog sends the response, then stops the access point, which drops its
  stations.
- If AP mode isn't on for those 2 minutes, the request has no effect.

#### RESTART

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | mode | 0 graceful, 1 immediate |
| 2 | 2 | | Reserved, 0 |
| 4 | 4 | timeout_ms | Graceful: the longest wait for the claim to be released, up to 600,000. 0 for 60,000. Immediate ignores it |

- The response has no fields. Airfrog sends it before it restarts.
- Graceful: CLAIM, OTA_BEGIN and EXT_BEGIN fail with ERROR RESTARTING once
  Airfrog has responded. Airfrog waits until the claim is released or timeout_ms
  passes, then closes every connection with 1001 and restarts. During a firmware
  update, or while the running firmware waits for OTA_CONFIRM, graceful fails
  with ERROR UPDATE_IN_PROGRESS.
- [RESTART_CANCEL](#restart_cancel) cancels a graceful restart while it
  waits.
- Immediate: Airfrog closes every connection with 1001 and restarts,
  abandoning a firmware update.
- A mode other than 0 or 1, the reserved field not 0, or a graceful
  timeout_ms over 600,000 fails with ERROR OUT_OF_RANGE.

#### RESTART_CANCEL

RESTART_CANCEL cancels a graceful [RESTART](#restart) while it waits. CLAIM,
OTA_BEGIN and EXT_BEGIN can then succeed again. If no graceful restart is
waiting, it has no effect.

The request and the response have no fields.

#### Extensions

An extension adds functions to Airfrog. Airfrog stores an extension image for
each installed extension. The image starts with this header. Airfrog returns the
metadata to clients without interpreting it, and runs the module.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 4 | magic | `AFXI` |
| 4 | 2 | model | The Airfrog model the module is compiled for. 0 for an extension without a module |
| 6 | 2 | | Reserved, 0 |
| 8 | 3 | wamr | The WAMR version the module is compiled for: major, minor, patch. 0 for an extension without a module |
| 11 | 1 | | Reserved, 0 |
| 12 | 4 | metadata_offset | Offset of the extension metadata in the image |
| 16 | 4 | metadata_len | Length of the extension metadata, 1 to 2,048 |
| 20 | 4 | module_offset | Offset of the compiled WASM module in the image |
| 24 | 4 | module_len | 0 for an extension without a module |
| 28 | variable | name | Text. The extension name: 1 to 32 lowercase ASCII letters, digits and hyphens, not starting or ending with a hyphen |

A client uses GET_HW_INFO's model and GET_FW_INFO's wamr to select the extension
image to install.

EXT_FINISH, EXT_REMOVE and SET_EXTENSIONS save the list of installed extensions
with Airfrog's settings. If the settings storage is full they fail with ERROR
NO_SPACE and make no changes.

#### GET_EXTENSIONS

The request has no fields.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | count | Number of installed extensions |
| 2 | list | entries | count entries, below, each after its 2-byte length, in list order |

| Entry offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | flags | <ul><li>Bit 0 TAB: the Tab checkbox is ticked</li><li>Bit 1 UNSIGNED: installed without a signature</li></ul> |
| 2 | 2 | wasm_state | <ul><li>0 no WASM module</li><li>1 running</li><li>2 stopped</li><li>3 not started</li></ul> |
| 4 | 2 | wasm_reason | For states 2 and 3, otherwise 0: <ul><li>1 timed out</li><li>2 crashed</li><li>3 not enough memory</li><li>4 built for another WAMR version</li><li>5 stopped by the extension</li><li>6 incompatible with this Airfrog firmware version</li><li>7 recovery boot</li></ul> |
| 6 | variable | header | The extension image header, as uploaded |

- A module stays stopped or not started until Airfrog restarts or the
  extension is installed again. Details of a crash are written to Airfrog's log.
- Reason 5 is used for a module that stopped itself, and for a module stopped
  because it can't be called again.
- Airfrog checks a module's imports when it starts the module. A module that
  imports a function this firmware doesn't provide isn't started, and has reason
  6.

#### Extension install

An install writes an extension image to Airfrog's flash and installs it.

```
   Client                              Airfrog
     |                                    |
     |------------ EXT_BEGIN ------------>|  size, SHA-256, flags, signature
     |<----------- EXT_BEGIN -------------|
     |------------ EXT_WRITE ------------>|  repeated, in order
     |<----------- EXT_WRITE -------------|
     |                ...                 |
     |------------ EXT_FINISH ----------->|
     |<----------- EXT_FINISH ------------|
     |                                    |
```

EXT_BEGIN:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 4 | size | Size of the extension image |
| 4 | 32 | sha256 | SHA-256 of the extension image |
| 36 | 2 | flags | Bit 0 TAB: tick the Tab checkbox |
| 38 | 2 | | Reserved, 0 |
| 40 | 74 | signature | The image's signature, or 74 zero bytes for an unsigned image |

EXT_WRITE has OTA_WRITE's fields, with data from the extension image.
EXT_FINISH has no request fields. The responses have no fields.

- An extension image whose name is installed is an update of that extension.
  Otherwise the new extension goes at the end of the list.
- An update ignores TAB. Airfrog sets UNSIGNED on an extension installed
  without a signature.
- A signature Airfrog can't check fails EXT_BEGIN with ERROR
  SIGNATURE_INVALID. An unsigned image installs only over serial and the
  access point started with the recovery button. Elsewhere EXT_BEGIN fails
  with ERROR NOT_PERMITTED. See [Signatures](#signatures).
- One install at a time per Airfrog. It ends on EXT_FINISH, successful or
  not, when its connection closes, on another EXT_BEGIN, or 10 s after its
  last EXT_BEGIN or EXT_WRITE. An EXT_BEGIN that fails with ERROR
  SIGNATURE_INVALID or NOT_PERMITTED doesn't end it. Another connection's
  EXT_BEGIN during an install fails with ERROR INSTALL_IN_PROGRESS.
- Airfrog hashes the data it wrote to flash and compares the hash with
  sha256, then checks the signature, before running the module.
- An update writes the new image into free space, then switches to it and
  frees the old one. A failed update leaves the old version installed.
- Extension images aren't moved once installed. EXT_BEGIN fails with ERROR
  NO_SPACE if no single free region is large enough for the image, even if the
  total free space is.
- At most 16 extensions can be installed. With 16 installed, EXT_FINISH of
  an extension image whose name isn't installed fails with ERROR NO_SPACE.
- While a graceful [RESTART](#restart) waits, EXT_BEGIN fails with ERROR
  RESTARTING.
- A size of 0, or a flag bit other than TAB, fails with ERROR OUT_OF_RANGE.

EXT_WRITE or EXT_FINISH on a connection without an install in progress closes
the connection with 4000.

#### EXT_REMOVE

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | variable | name | Text. The extension name |

- The response has no fields.
- Airfrog stops the module, releases the target if the module claimed it,
  deletes the extension image and its saved values, and removes the extension
  from the list.
- An unknown name fails with ERROR OUT_OF_RANGE.

#### SET_EXTENSIONS

SET_EXTENSIONS sets the list order and the Tab checkboxes.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | count | |
| 2 | list | entries | count entries, below, each after its 2-byte length, in the new order |

| Entry offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | flags | Bit 0 TAB: tick the Tab checkbox. Other bits are reserved, 0 |
| 2 | 2 | | Reserved, 0 |
| 4 | variable | name | Text |

- The response has no fields.
- Every installed extension must be listed exactly once, without a reserved flag
  set. Otherwise SET_EXTENSIONS fails with ERROR OUT_OF_RANGE and makes no
  changes.

#### GET_EXTENSION_METADATA

Request:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | variable | name | Text. The extension name |

Response:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | rest | metadata | The extension metadata, unchanged from the extension image. At most 2,048 bytes |

- A client reads the version, display name and UI address from the metadata.
- An unknown name fails with ERROR OUT_OF_RANGE.

#### Status LED and RGB LED

GET_STATUS_LED, SET_STATUS_LED, LOCATE, GET_RGB and SET_RGB work over every
interface, including serial.

#### GET_STATUS_LED

The request has no fields.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | mode | 0 automatic, 1 off, 2 on |

#### SET_STATUS_LED

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | mode | 0 automatic, 1 off, 2 on |

- The response has no fields.
- An override stays until mode 0 is sent or Airfrog restarts.
- Airfrog may temporarily ignore an override to display its own status.
- Any other mode value fails with ERROR OUT_OF_RANGE.

#### LOCATE

The status LED displays the locate pattern for a time set by the firmware,
then returns to what it was displaying. Sending LOCATE again before the
pattern ends restarts it.

The request and the response have no fields.

#### GET_RGB

Additional RGB LEDs can be chained after the on-board RGB LED. Airfrog
stores two sets of colours:

- The current RGB LED colours are stored in RAM. They're the colours the LEDs
  were last set to.
- The boot colours are stored in flash and applied at boot.

GET_RGB returns both.

The request has no fields.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | max_count | The maximum number of colours SET_RGB supports |
| 2 | 2 | count | Number of current RGB LED colours. This is the maximum number of LEDs set since boot. At least 1 as the on-board LED is always set at boot. Airfrog can't detect how many LEDs are fitted |
| 4 | 3 each | colours | The current RGB LED colours starting with the on-board LED |
| | 2 | boot_count | Number of boot colours, at least 1. The default is one colour, off |
| | 3 each | boot_colours | The boot colours starting with the on-board LED |

Each colour is:

| Offset | Size | Field |
|---|---|---|
| 0 | 1 | red |
| 1 | 1 | green |
| 2 | 1 | blue |

#### SET_RGB

SET_RGB sets the current RGB LED colours, the stored boot colours or both.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | flags | Bit 0 CURRENT: set the current RGB LED colours. Bit 1 BOOT: store the boot colours. Other bits reserved, 0 |
| 2 | 2 | count | Number of colours, 1 to max_count |
| 4 | 3 each | colours | The colours starting with the on-board LED |

- The response has no fields.
- Only the first count LEDs are set.
- If Airfrog's settings storage is full, the request fails with ERROR
  NO_SPACE.
- If storing the boot colours fails for any other reason, the request fails
  with ERROR INTERNAL_ERROR.
- If both CURRENT and BOOT are set, the boot colours are stored first. If
  that fails, the current RGB LED colours aren't set.
- The request fails with ERROR OUT_OF_RANGE if:
  - neither flag is set
  - a reserved flag is set
  - count is 0
  - count is over max_count

### CLAIM and RELEASE

The [services](#services)' operations that require the claim, and IDENTIFY, can
only be used while the client holds the claim. One client or extension holds it
at a time.

CLAIM:
- Succeeds if no one holds the claim, or this client already holds it,
  regardless of TARGET.
- Fails with ERROR BUSY if another client or an extension holds it.
- Fails with ERROR RESTARTING while a graceful [RESTART](#restart) waits,
  including for the client that holds the claim. That client's claim continues
  until it ends as described below.

The claim ends on any of these:
- RELEASE
- the client's connection closing
- 10 s after the response to the client's last CLAIM, its last IDENTIFY, or
  its last TARGET_CMD to an operation that requires the claim.

The 10 s is measured from the response, so the claim doesn't end while one of
these requests is in progress.

RELEASE succeeds whether or not the client holds the claim.

The claim is kept when TARGET changes.

### TARGET_CMD

TARGET_CMD sends a command to one of the target's services, for example a
PICOBOOT command or a memory read. Each service defines its operations and
their fields.

Request:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | service | Service ID, one of those in TARGET's services |
| 2 | 2 | operation | One of the service's operations |
| 4 | rest | fields | The operation's request fields |

The response is the operation's response fields.

| Condition | Result |
|---|---|
| Service or operation not in TARGET's services | ERROR NOT_OFFERED |
| Service or operation no longer supported during the command, for example because the target reset | ERROR NOT_OFFERED. Airfrog then sends TARGET |
| Operation requires the claim and this client doesn't hold it | ERROR NOT_CLAIMED |
| The target or its firmware stops responding to Airfrog for 3 s | ERROR TRANSFER_FAILED |
| The operation's timeout_ms expires | ERROR TRANSFER_FAILED |
| The firmware discards the PICOBOOT command packet or RBCP frame | ERROR TRANSFER_FAILED |
| Airfrog is out of memory | ERROR INTERNAL_ERROR |
| Unknown operation or wrong field length | Connection closed with 4000 |
| PICOBOOT command rejected by the target | Normal response containing PICOBOOT's status |

### EXT_CMD and EXT_NOTIFY

EXT_CMD is a command from a client to an extension's WASM module. Request:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | variable | name | Text. The extension name |
| | rest | data | 0 to 4,096 bytes, the minimum HELLO max_transfer |

The response is data: the reply the module set while handling the command,
empty if none. Airfrog sends it when the module's command event handler
returns. A handler that runs for more than 100 ms is stopped, and EXT_CMD fails
with ERROR NOT_RUNNING.

EXT_NOTIFY is a notification from a module. It has the same fields as an
EXT_CMD request. A module sends it to one client or to every client. It is
dropped if that client has disconnected.

- No extension of that name: ERROR OUT_OF_RANGE.
- No WASM module, the module isn't running, or Airfrog stopped it while
  handling the command: ERROR NOT_RUNNING.
- The module hasn't registered a command event handler: ERROR NOT_OFFERED.
- Airfrog is out of memory or can't queue the command: ERROR INTERNAL_ERROR.
- A name over 32 bytes or a wrong length closes the connection with 4000.
- EXT_CMD doesn't require the claim and isn't available over serial.
- A module is provided with a handle for the client, not the client's address.
- A module can't set the ERROR code. It reports its own errors in its reply
  data.

## Services

A service is a set of operations that Airfrog performs for a client. Each
service has a 2-byte ID. TARGET lists the services and operations that are
currently supported. Each service defines its operations and whether each
requires the claim.

| ID | Service | Description | Depends on | Claim |
|---|---|---|---|---|
| 1 | RESET | Resets the target, optionally into its bootloader, with pins from the pin map or provided by the client | Airfrog's pins | Yes |
| 2 | SWD_MEMORY | Reads and writes target memory over SWD | Arm debug, any Arm MCU | WRITE only |
| 3 | PICOBOOT_RP2350_SWD | Runs PICOBOOT commands against the RP2350's boot ROM, over SWD | The RP2350 | Yes |
| 4 | PICOBOOT_ORICP | Passes PICOBOOT commands to the firmware, over ORICP | One ROM's firmware | Yes |
| 5 | RBCP_ORICP | Passes RBCP frames to the firmware, over ORICP | One ROM's firmware | Yes |
| 6 | GPIO | Sets Airfrog's own pins high, low or released, and reads them. These are Airfrog's GPIOs, not the target's. A target pin is affected only where it's wired to one of them | Airfrog's header pins | Yes |
| 7 | PICOBOOT_RP2040_SWD | Runs PICOBOOT commands against the RP2040's boot ROM, over SWD | The RP2040 | Yes |

- GPIO and RESET_PINS are supported regardless of the result of identification.
- SWD_MEMORY is offered on any Arm MCU whose memory Airfrog reaches over SWD,
  including while firmware runs. Airfrog doesn't check whether a read or
  write is safe.
- While a client holds the claim and uses GPIO, Airfrog doesn't use those pins
  itself for SWD or I2C.
- Commands arrive over WiFi, so timing between them is only accurate to
  several milliseconds. Use RESET for timed sequences.

### RESET

| ID | Operation | Fields |
|---|---|---|
| 1 | RESET | None. Uses the active pin map's reset pin, level and timing |
| 2 | RESET_BOOT | None. As RESET, plus the pin map's boot pin |
| 3 | RESET_PINS | Pins, levels and timings provided by the client, below |

GET_PIN_MAP returns the active pin map's roles and timings.

RESET_PINS fields:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 8 | reset_pin | [Pin](#pins), for example `J1-4` |
| 8 | 2 | reset_level | Level that holds the target in reset: 1 low, 2 high |
| 10 | 2 | reset_ms | How long reset is held |
| 12 | 8 | boot_pin | Pin, or all zero bytes for none |
| 20 | 2 | boot_level | Level that selects the bootloader: 1 low, 2 high |
| 22 | 2 | boot_delay_ms | Time from reset starting to the boot pin being set |
| 24 | 2 | boot_hold_ms | How long the boot pin is held after reset ends |
| 26 | 2 | | Reserved, 0 |

- The response has no fields. Airfrog sends TARGET with state IDENTIFYING,
  then the response once the reset sequence has finished and the pins are
  released. The response doesn't wait for the boot window or identification.
  A later TARGET reports the result of identification.
- RESET is supported when the active pin map has a reset pin. RESET_BOOT is
  supported when it also has a boot pin. RESET_PINS is always supported.
- An unsupported level for the pin fails with ERROR OUT_OF_RANGE.
- Each time is limited to 10,000 ms. A value outside that, or a reset_ms of 0,
  fails with ERROR OUT_OF_RANGE.
- The boot pin is set while reset is held. With a boot pin, a boot_delay_ms of
  reset_ms or more fails with ERROR OUT_OF_RANGE.
- Holding the target in reset indefinitely is a GPIO operation.

### SWD_MEMORY

READ (operation 1) reads the target's memory through the MCU's memory access
port. WRITE (operation 2) writes it.

READ fields:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 4 | address | Start address, a multiple of width |
| 4 | 4 | length | Bytes to read, a multiple of width, from width up to HELLO's max_transfer |
| 8 | 2 | width | Bytes per access: 1, 2 or 4 |
| 10 | 2 | flags | Bit 0 NON_SECURE: make Non-secure accesses |

Response: the data, length bytes.

- NON_SECURE must be set when TARGET's swd has SECURE_STATE set and
  SECURE_ACCESS clear.
- A width the access port doesn't support, a misaligned address or length, a
  length of 0 or over HELLO's max_transfer, or NON_SECURE clear when it must be
  set: ERROR OUT_OF_RANGE.
- An address that faults: ERROR MEMORY_FAULT. No data is returned.
- No response from the target: ERROR TRANSFER_FAILED.

WRITE fields:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 4 | address | Start address, a multiple of width |
| 4 | 2 | width | Bytes per access: 1, 2 or 4 |
| 6 | 2 | flags | Bit 0 NON_SECURE, as in READ |
| 8 | rest | data | The bytes to write: a multiple of width, from width up to HELLO's max_transfer |

- The response has no fields.
- READ doesn't require the claim. WRITE does, and fails with ERROR NOT_CLAIMED
  without it.
- These fail with ERROR OUT_OF_RANGE, as in READ:
  - a width the access port doesn't support
  - a misaligned address or length
  - no data, or data over HELLO's max_transfer
  - NON_SECURE clear when it must be set
- An address that faults: ERROR MEMORY_FAULT. Bytes before the faulting
  address may have been written.
- No response from the target: ERROR TRANSFER_FAILED.
- A request shorter than address, width and flags closes the connection with
  4000.
- Writing to a flash address doesn't program flash.
- Writing to a running target doesn't halt or synchronise it.

### PICOBOOT_RP2350_SWD, PICOBOOT_RP2040_SWD and PICOBOOT_ORICP

COMMAND (operation 1) runs one PICOBOOT command, as the MCU's datasheet
defines them (RP2350 datasheet section 5.6.4). The RP2040's PICOBOOT has
REBOOT, not REBOOT2, and doesn't have the RP2350's OTP and GET_INFO commands.
Over PICOBOOT_ORICP, One ROM's firmware also accepts its picobootx commands.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 4 | timeout_ms | The maximum time for the whole command. 0 for no limit |
| 4 | 32 | packet | The PICOBOOT command packet. Its dTransferLength is at most HELLO's max_transfer |
| 36 | rest | out_data | dTransferLength bytes when bit 7 of bCmdId is clear. Absent otherwise |

| Response offset | Size | Field | Description |
|---|---|---|---|
| 0 | 16 | status | As PICOBOOT's GET_COMMAND_STATUS returns it, RP2350 datasheet section 5.6.5.2 |
| 16 | rest | in_data | dTransferLength bytes when bit 7 of bCmdId is set and dStatusCode is OK. Absent otherwise |

INTERFACE_RESET (operation 2) resets the PICOBOOT interface as INTERFACE_RESET
does over USB, RP2350 datasheet section 5.6.5.1. Neither the request nor the
response has fields.

- The status in a response is the status of the command in the request.
- After TRANSFER_FAILED the command may have run in part. When the target or
  its firmware stopped responding, Airfrog has also reset the PICOBOOT
  interface.
- PICOBOOT_RP2350_SWD also fails with TRANSFER_FAILED when a boot ROM
  function doesn't return within 5 s.
- When the connection closes during a command, Airfrog stops the command and
  resets the interface. The command may have run in part.

PICOBOOT_RP2350_SWD's commands behave as over USB, with these differences:

- Airfrog halts the bootloader at the first COMMAND. Its USB interfaces then
  stop responding until the target resets.
- A WRITE to SRAM8 and SRAM9, 0x20080000 to 0x20081FFF, fails with
  INVALID_ADDRESS. Airfrog uses them for the boot ROM's functions.
- REBOOT2 with REBOOT_TO_RISCV fails with NOT_PERMITTED.
- PICOBOOT's GET_INFO with UF2_STATUS returns zeros.
- PICOBOOT's GET_INFO fails with INVALID_TRANSFER_LENGTH unless
  dTransferLength is a multiple of 4 from 4 to 256.
- EXCLUSIVE_ACCESS has no effect.
- An OTP row whose Secure permission is stricter than its bootloader
  permission fails with NOT_PERMITTED.

PICOBOOT_RP2040_SWD's commands behave as over USB, with these differences:

- Airfrog halts the bootloader at the first COMMAND. Its USB interfaces then
  stop responding until the target resets.
- A packet with a bad magic, or with a bCmdId the bootloader doesn't have,
  fails with UNKNOWN_CMD. Over USB both endpoints stall.
- A READ or WRITE whose bit 7 of bCmdId doesn't match the direction of its
  data fails with INVALID_TRANSFER_LENGTH.
- A WRITE to SRAM4 and SRAM5, 0x20040000 to 0x20041FFF, fails with
  INVALID_ADDRESS. Airfrog uses them for the boot ROM's functions.
- FLASH_ERASE, and a READ or WRITE of flash, don't require EXIT_XIP first.
  Airfrog puts the flash in serial mode to erase and program it, and in XIP
  mode to read it.
- A WRITE to flash that ends part way through a page fills the rest of the
  page with 0xFF, which leaves that flash unchanged.
- VECTORIZE_FLASH makes its address checks and responds with OK. It doesn't
  copy the table, and later commands don't use one.
- EXEC runs the function on core 0 with interrupts masked. A function that
  doesn't return within 5 s fails with TRANSFER_FAILED and leaves core 0
  halted.
- EXCLUSIVE_ACCESS has no effect.
- Every access is 32-bit. A WRITE to RAM that starts or ends part way through
  a word writes back the rest of that word as it was read.

### RBCP_ORICP

FRAME (operation 1) passes one
[RBCP](https://github.com/piersfinlayson/rom-bus-control-protocol) command
frame to the firmware and returns its response.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 4 | timeout_ms | The maximum time for the whole command. 0 for no limit |
| 4 | 4 | length | Bytes of response data to return, at most HELLO's max_transfer |
| 8 | rest | frame | The RBCP command frame: GROUP, CMD and argument bytes |

| Response offset | Size | Field | Description |
|---|---|---|---|
| 0 | 8 | header | The RBCP response header |
| 8 | rest | data | length bytes of response data. Bytes past the end of the firmware's response data are 0 |

- Airfrog sends the response once the RBCP header's progress is COMPLETE.
- Each response is the firmware's response to the frame in its request.
- Any RBCP frame is allowed, RBCP_RESET included.

### GPIO

SET (operation 1) sets one pin.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 8 | pin | [Pin](#pins) |
| 8 | 2 | level | 0 released, 1 low, 2 high |
| 10 | 2 | | Reserved, 0 |

GET (operation 2) reads one pin.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 8 | pin | Pin |

| Response offset | Size | Field | Description |
|---|---|---|---|
| 0 | 2 | level | 1 low, 2 high |
| 2 | 2 | | Reserved, 0 |

- An unsupported level for the pin, or a GET of an unreadable pin, fails with
  ERROR OUT_OF_RANGE.
- Setting or reading J2-7 or J2-8 stops Airfrog's console and [messages over
  serial](#over-serial) until the claim ends.
- When the claim ends, Airfrog releases every pin and resumes its own use of
  them.
- Airfrog can't detect a reset performed using GPIO. A client can send
  IDENTIFY to identify the target again.

## Pins

Every AWP field that refers to one of Airfrog's pins is 8 bytes of ASCII text,
padded with zero bytes. Airfrog accepts:
- connector names, always: `J1-5`, `J2-7` and so on, as printed on the board
- the active pin map's names as well.

A name Airfrog doesn't recognise fails with ERROR OUT_OF_RANGE.

A pin map is a set of names for Airfrog's pins. A board defines how a target is
wired to Airfrog: its pin map and reset timings. Each supported board has its
own ID:

| ID | Board |
|---|---|
| 0 | None |
| 1 | Pico |
| 2 | Pico 2 |
| 3 | Blue Pill |
| 4 | Black Pill |
| 0x100 | One ROM `fire-24-c` |
| 0x101 | One ROM `fire-24-d` |
| 0x102 | One ROM `fire-24-e` |
| 0x103 | One ROM `fire-24-eadb01` |
| 0x104 | One ROM `fire-24-f` |
| 0x105 | One ROM `fire-24-g` |
| 0x106 | One ROM `fire-28-a` |
| 0x107 | One ROM `fire-28-b` |
| 0x108 | One ROM `fire-28-c` |
| 0x109 | One ROM `fire-28-d` |
| 0x10A | One ROM `fire-32-a` |
| 0x10B | One ROM `fire-32-b` |
| 0x10C | One ROM `fire-32-c` |
| 0x10D | One ROM `fire-40-a` |
| 0x10E | One ROM `fire-40-b` |
| 0x10F | One ROM `fire-40-c` |

## Close codes

When Airfrog closes a connection, the close code contains the reason. When
Airfrog is very low on memory, it ends the connections of clients that have
stopped receiving, without a close code. Codes 4000 to 4999 are AWP's own. Codes
below 4000 are WebSocket's.

| Code | Name | When |
|---|---|---|
| 1001 | Going away (WebSocket's) | No message or pong from the client for 15 s, or Airfrog restarting after OTA_FINISH or RESTART |
| 1011 | Internal error (WebSocket's) | Airfrog doesn't have enough free memory to receive the client's message |
| 4000 | Protocol error | A message this document doesn't allow. For example: a text message, an unknown type, a wrong length, a second request before the response, or a request before login other than LOGIN and those [Interfaces](#interfaces) allows |
| 4001 | Bad counter or hmac | A counter that isn't one more than the last in its direction, or an hmac that doesn't match. Sent by either side |
| 4002 | Login failed | Wrong proof in LOGIN |
| 4003 | Password changed | After SET_PASSWORD, on every connection |
| 4004 | Too many connections | Every connection is in use, or Airfrog doesn't have enough free memory for another, when a client connects. Airfrog completes the upgrade, then closes the new connection. The connections already open stay open |
| 4005 | Login timeout | A password is set and LOGIN didn't arrive within 5 s of HELLO |
| 4006 | Network settings changed | After SET_WIFI_STA or SET_HOSTNAME, on every connection. After SET_WIFI_AP while AP mode is on, on every connection over the access point |
| 4007 | Too many failed logins | LOGIN while logins are blocked after a failed login. The reason is the seconds until logins are accepted again |

## Over serial

J2 is Airfrog's serial connector. Airfrog's log is on its TX at 115200 baud,
8 data bits, no parity, 1 stop bit, and Airfrog reads HELLO, TARGET and
AIRFROG_CMD messages on its RX at the same speed. Commissioning uses them to
send Airfrog's settings.

A message is one line of text:

```
@af <base64>\n
```

- base64 is the standard alphabet with padding, of the message: the header
  followed by the payload. counter and hmac are 0 and aren't checked.
- A carriage return before the newline is ignored.
- Every other line is log. Airfrog doesn't write a log line that starts with
  `@af `, and writes each message line in one piece, so log output never splits
  it.
- Airfrog discards a line longer than 8,192 bytes.

Airfrog accepts HELLO, TARGET and AIRFROG_CMD requests:

- HELLO's request has no payload. Its response is HELLO's payload, with ns 0
  and interface 1, and has RESPONSE set.
- TARGET works as over the WebSocket, without login. Airfrog only sends TARGET
  as a response, so a client must request it again to detect changes.
- AIRFROG_CMD works as over the WebSocket, without login, except that the
  [firmware update](#firmware-update) commands, OTA_BEGIN to OTA_CONFIRM, are
  unknown commands over serial. The extension commands work as over the
  WebSocket. SET_PASSWORD doesn't require login over serial with a password set,
  so a forgotten password can be reset over serial without erasing Airfrog's
  settings.
- The response is AIRFROG_CMD, HELLO, TARGET or ERROR, as over the WebSocket.
- Where the WebSocket would close the connection, Airfrog discards the
  request and writes a log line with the reason. It doesn't respond.

A client sends a request and waits for its response before sending another.
Commands that close WebSocket connections, for example SET_PASSWORD, close
them when sent over serial as well.

## Browsers

`crypto.subtle` is unavailable to a page served over `http://`. A browser
client computes SHA-256, HMAC-SHA256 and PBKDF2-HMAC-SHA256 in JavaScript. It
generates nc and SET_PASSWORD's salt with `crypto.getRandomValues`, which is
available over `http://`.

## Versioning

- HELLO's revision is the revision of AWP that Airfrog implements. This
  document is revision 1. A new revision may only add to AWP: fields, commands, operations, message types or
  codes. Each addition increments the revision, and this specification
  records the revision that added each item. Unmarked items are in revision 1.
- A change that older clients can't handle is a new subprotocol.
- A payload gains fields by appending them.
- Only the contents of a file or of memory, or data for the target or an
  extension, may end a message without a length, and such a message can't gain
  fields. This covers:
  - OTA_WRITE and EXT_WRITE
  - GET_EXTENSION_METADATA's response
  - SWD_MEMORY's READ response and WRITE
  - PICOBOOT's out_data and in_data
  - RBCP_ORICP's frame and response data
  - EXT_CMD and EXT_NOTIFY
- A changed format for one of these is a new command, operation or message
  type.
- A client includes a newer request field only if HELLO's revision defines
  it. Airfrog closes the connection with 4000 on a request longer than its
  revision defines.
- A request may omit fields added in later revisions. Each such field's
  definition states what Airfrog does when it is omitted.
- Clients must ignore message types and flag bits they don't recognise, and
  response bytes beyond the fields their revision defines. They must treat an
  unrecognised error code as a failure.
