# Installing laps

## GL.iNet Mango 2 (GL-MG1300)

These steps cross-compile `lapsRelay` on your computer, then install it on the router as a service that starts at boot.

Tested with GL.iNet firmware 4.11.2 (OpenWrt 22.03.4, `ramips/mt7621`, `mipsel_24kc`). The older Mango, the GL-MT300N-V2, has a different chip and has not been tested.

In the commands below, replace `<router-ip>` with the router's LAN address. The GL.iNet default is `192.168.8.1`.

### Before you start

You need:

- Docker, running
- The laps submodules: `git submodule update --init --recursive`
- The router's admin password, which is also its SSH password for `root`

### 1. Set up an SSH key

The router accepts Ed25519 and RSA keys, but not ECDSA. This creates an Ed25519 key and adds it to the router. Enter the admin password when asked.

```bash
ssh-keygen -t ed25519 -f ~/.ssh/id_ed25519_mango
```

```bash
ssh root@<router-ip> 'cat >> /etc/dropbear/authorized_keys && chmod 600 /etc/dropbear/authorized_keys' < ~/.ssh/id_ed25519_mango.pub
```

If you give the key a passphrase, run `ssh-add ~/.ssh/id_ed25519_mango` so that the installer does not ask for it repeatedly.

### 2. Build

From the top of the laps repository:

```bash
make image-openwrt-mt7621
```

This writes a static binary to `build-openwrt-mt7621/lapsRelay`. The first build takes longer because it downloads the OpenWrt toolchain and compiles OpenSSL.

### 3. Install

```bash
scripts/install-openwrt.sh root@<router-ip> -i ~/.ssh/id_ed25519_mango
```

The installer copies these files to the router, then enables and starts the service:

| Path on the router | Contents |
|---|---|
| `/usr/bin/lapsRelay` | The relay |
| `/etc/init.d/laps` | The service |
| `/etc/config/laps` | Settings. Kept if it already exists |
| `/etc/laps/` | TLS certificate and key. Self-signed ones are created if there are none |

On a first install, the message `Command failed: ubus call service delete ... (Not found)` is harmless. It means there was no earlier copy to stop.

To update laps, build and install again. Do the same if a router firmware upgrade removes it.

### 4. Set the relay URL

Set the relay URL in your clients to:

```
moq://<router-ip>:33435
```

For example, with the default router address, use `moq://192.168.8.1:33435`.

- The relay uses QUIC, so the port is **UDP** 33435. If a client cannot connect, check that a firewall on the client's computer is not blocking it.
- If you change `port` in `/etc/config/laps`, use that port in the URL.
- The certificate is self-signed. Clients that verify certificates need to trust `/etc/laps/server-cert.pem`, or you can replace the certificate and key with your own. The key must be readable by the user `nobody`.
- With the router's default firewall, the relay can be reached from the LAN but not from the WAN, guest or IoT networks.

To test the relay, build laps for your own computer with `make`, then run:

```bash
build/src/relay_health_check --uri moq://<router-ip>:33435
```

It prints `ok` if a message was published and received through the relay.

### Watch the logs

Follow the logs live, and press Ctrl-C to stop:

```bash
ssh -i ~/.ssh/id_ed25519_mango root@<router-ip> logread -e laps -f
```

Show the recent logs and exit:

```bash
ssh -i ~/.ssh/id_ed25519_mango root@<router-ip> logread -e laps
```

The router keeps logs in memory, so they are lost when it reboots.

For more detail, turn on debug logging by running this on the router:

```bash
uci set laps.relay.debug=1 && uci commit laps && /etc/init.d/laps restart
```

Set it back to `0` in the same way when you are done.

### Change settings

Edit `/etc/config/laps` on the router, then run `/etc/init.d/laps restart`.

| Option | Default | Meaning |
|---|---|---|
| `enabled` | `1` | Set to `0` to stop the service from starting |
| `port` | `33435` | UDP port for clients |
| `peer_port` | `33434` | UDP port for other relays |
| `endpoint_id` | Router's hostname | Name of this relay |
| `object_ttl` | `5000` | Object lifetime in milliseconds |
| `cache_duration` | `10000` | How long to cache objects, in milliseconds. Must be a multiple of 1000 and larger than 1000, or the relay closes connections when objects arrive. Lower than the relay's usual 60000 because the router has only 128 MB of memory |
| `node_type` | Not set (`edge`) | `edge`, `via` or `stub` |
| `peer` | None | Another relay to connect to, as `list peer 'host:port'`. Repeat the line for more |
| `debug` | `0` | Set to `1` for debug logging |

### Stop or remove laps

Run these on the router. To stop laps and keep it from starting at boot:

```bash
/etc/init.d/laps stop && /etc/init.d/laps disable
```

To remove it completely, including its settings and certificate, run that command first and then:

```bash
rm -r /usr/bin/lapsRelay /etc/init.d/laps /etc/config/laps /etc/laps
```

## GL.iNet Slate 7 Pro (GL-BE10000)

Most steps are the same as for the [Mango 2](#glinet-mango-2-gl-mg1300). This section covers what is different.

These steps are for GL.iNet firmware 4.8.8 (OpenWrt 21.02, `mediatek/mt7987`, `aarch64_cortex-a53`).

You need Docker, the laps submodules and the router's admin password, as in [Before you start](#before-you-start).

### Slate 7 Pro: set up an SSH key

This router accepts ECDSA keys as well as Ed25519 and RSA. If you do not have a key, create one with `ssh-keygen -t ed25519`. Then add it to the router, using the name of your own public key file:

```bash
ssh root@<router-ip> 'cat >> /etc/dropbear/authorized_keys && chmod 600 /etc/dropbear/authorized_keys' < ~/.ssh/id_ed25519.pub
```

If your key does not have one of the default names in `~/.ssh`, add `-i <key-file>` to the commands below.

### Slate 7 Pro: build

From the top of the laps repository:

```bash
make image-openwrt-arm64
```

This writes a static binary to `build-openwrt-arm64/lapsRelay`. It builds in an ARM64 container, so it is much slower on a computer that is not ARM.

### Slate 7 Pro: install

```bash
scripts/install-openwrt.sh root@<router-ip>
```

The installer detects the type of router and picks the matching binary. It installs the same files as on the Mango 2.

This router has 1 GB of memory, so the installer sets `cache_duration` to `60000`, the relay's usual value.

### Slate 7 Pro: use the relay

Set the relay URL in your clients to:

```
moq://<router-ip>:33435
```

The notes under [Set the relay URL](#4-set-the-relay-url) also apply here.

Follow the logs live, and press Ctrl-C to stop:

```bash
ssh root@<router-ip> logread -e laps -f
```

Debug logging, settings, and stopping or removing laps work as described for the Mango 2.
