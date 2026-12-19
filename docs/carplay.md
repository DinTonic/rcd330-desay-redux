# Using wireless CarPlay

## First pairing

The dongle is always visible for pairing until the first phone has paired. After that, it is visible only while
**Add phone** in App-Connect is open (5 minutes; see [Several phones](#several-phones)). `WCP_PAIR_AT_START=1` in `wcp.conf` also makes it visible for 5 minutes after each radio start, as older
versions did ([switches-and-logs.md](switches-and-logs.md#settings)).

1. Turn on the car and radio, with the dongle plugged in. Wait about a minute.
2. On the iPhone, open **Settings > General > CarPlay**. **RCD330 AIR** appears under **Other Cars** (Available Cars on
   some iOS versions). Start here, not from Settings > Bluetooth: from the Bluetooth list the iPhone looks for
   ordinary Bluetooth audio, which the dongle does not offer.
3. Tap **RCD330 AIR**, then **Pair** if asked. The radio confirms by itself.
4. Choose **Use CarPlay**. Allowing CarPlay while the phone is locked makes reconnecting automatic.
5. The radio sends its Wi-Fi details over Bluetooth, and the phone joins the radio's network (`RCD330-…`). You
   never type a password. CarPlay opens on the screen.

If the phone still remembers **RCD330 AIR** (or **330air** from an older build) or an `RCD330-…` network from before a flash or another dongle, forget
both on the phone first. Otherwise pairing fails with "can no longer connect".

## Every day

- At each start the radio reconnects to the phones it knows, most recently used first. CarPlay opens by itself
  about 20 seconds after the car is switched on.
- Calls, music, navigation and Siri go over Wi-Fi through CarPlay. The car's microphone works in calls.
- **Car off:** the radio goes to standby. After 2 minutes (`WCP_STANDBY_GRACE`) the access point and Bluetooth
  go off to save the battery, and come back when the car is switched on. A shorter stop keeps the phone on the
  car's Wi-Fi.
- **Wired CarPlay** still works as stock with the dongle unplugged.

## The car's own Bluetooth

The car now has two Bluetooth devices: the radio's own (its usual name, for calls and music without CarPlay) and
**RCD330 AIR** (the dongle, for setting up CarPlay). If calls or audio go to the wrong place, forget the radio's own
Bluetooth on the phone.

## Several phones

The radio remembers up to eight phones. With the dongle in, **App-Connect** shows them as tiles, like the radio's
presets: the phone in use first, then the most recently used ([phones-screen.md](phones-screen.md)).

- **Tap a phone** to connect it. If another phone is in use, the radio asks first, then hands the car over. Tap the
  phone in use to go back to CarPlay or Android Auto.
- **Add phone** makes the car visible for pairing for 5 minutes. The screen says where to start on the phone and
  follows the pairing as it happens. A phone paired there takes the car at once.
- **Disconnect** ends the session in use. The car then waits until you tap a phone, or until it is next started.
- **Forget** puts a bin under every phone. Tap a bin, then **Forget**. Forget **RCD330 AIR** on the phone as well.
- **Info** has short pages on pairing, troubleshooting and the versions.

`wcp-appconnect-off` on a card turns all this off; App-Connect is then stock. `WCP_UI_SCREEN=0` in `wcp.conf`
brings back the older Phones button and list instead of the tiles.

## If something goes wrong

Put the log card (an empty `wcp-logs` folder) in the radio; see [switches-and-logs.md](switches-and-logs.md).

| What you see | What to do |
|---|---|
| No **RCD330 AIR** on the phone | Once a phone has paired, tap **Add phone** in App-Connect and pair within 5 minutes. `wcp-logs/usb.txt` should list the dongle; `wcp.log` says "no supported dongle" if its ID is not known |
| Pairs, but CarPlay never opens | Collect `wcp-logs`: `wcp.log` shows how far the set-up got |
| "Could not connect" | Restart the radio. If it repeats, collect `wcp-logs` |
| The radio restarts or freezes with the dongle in | Unplug the dongle. After three failed starts the radio turns wireless off by itself |
| "Loading USB…" keeps coming back, or the dongle is slow to appear | The dongle still has its virtual CD: turn it off with rtl-nocd ([dongles.md](dongles.md#the-virtual-cd-turn-it-off-before-use)) |
| A USB stick or SD card is not seen | Put `wcp-hotplug-off` on the other card, or restart with the dongle in from the start |
| You want stock CarPlay back | An empty `wcp-off` file on a card, then restart the radio. `wcp-on` turns it back on |

When reporting a problem, send the `wcp-logs` folder, but delete `wifi.txt` from it: it holds the access point's
password. (In the desay-aa image the folder is `logs`, for both projects, with no password in it and names and
addresses replaced by tokens.)
