# SSH into the radio

A root shell on the radio from a laptop joined to the dongle's access point, for debugging and reading logs.

**It is not a recovery path.** SSH only runs when the radio starts this project's code, the dongle works and the
access point is up. It is gone after `wcp-off` or a crash fallback, or if the radio does not boot.

## Set up

1. Make a key pair for the radio, once:

   ```bash
   ssh-keygen -t ed25519 -f ~/.ssh/rcd330
   ```

2. Copy `~/.ssh/rcd330.pub` (the **.pub** file, never the private key) to the root of a card as
   `wcp-ssh-key.pub`. Up to 8 keys, one per line (`ssh-ed25519`, `ssh-rsa` or `ecdsa-sha2-*`).
3. Also make a `wcp-logs` folder on the card, and put the card in the radio. Within about 10 seconds the key is
   installed, and `wcp-logs/wifi.txt` holds the network name, the password and the radio's host key. The network
   name, the password and the radio's address are also on App-Connect's Phones screen, Settings > About, with no
   card: the only place in an image whose card copier is an add-on's (`WCP_CARD_LOGS=0`, the desay-aa image), which
   never writes the password to a card.
4. Join the laptop to that network (5 GHz), then:

   ```bash
   ssh -i ~/.ssh/rcd330 root@192.168.43.1
   ```

Copy files with `scp -O` (the radio has no SFTP). The key stays on the radio across restarts; a new
`wcp-ssh-key.pub` replaces it. The laptop and the iPhone can be on the access point together.

## Security

- Logging in needs both the access point's password (WPA2, 32 random characters) and a private key whose public
  half was put on a card in this radio. Password logins are off. SSH listens only on `192.168.43.1`.
- `wifi.txt` holds the Wi-Fi password in plain text: delete it from the card when done, or set `WCP_LOG_WIFI=0`.
- Root can change anything, including `/svp`. Do not write to the system partitions unless you mean to.

## Switches

| Switch | Effect |
|---|---|
| `wcp-ssh-off` on a card | Stops SSH at once and keeps it off |
| `wcp-ssh-on` on a card | Allows it again from the next start |
| `WCP_SSH=0` in `/storage/data/wcp/wcp.conf` | SSH never starts |
