# Using wireless CarPlay

## First pairing

The dongle is visible for pairing for 5 minutes after each radio start, and always until a phone has paired.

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

The radio remembers up to eight phones. In **App-Connect**, the screen shows the name of the phone that is
connected (or was used last), and a **Phones** button next to **Info** opens a list:

- tap a phone to hand the car to it (• marks the one in use);
- **+ Add phone** makes the car visible for pairing for 5 minutes;
- the **✕** at the end of a phone's row forgets it: tap it once ("Forget this phone?"), then again within 5
  seconds. The car drops that phone's pairing and, if it was the last, becomes visible for a new one. Forget
  **RCD330 AIR** on the phone as well.

`wcp-appconnect-off` on a card turns the phone name and the Phones button off; App-Connect is then stock.

## If something goes wrong

Put the log card (an empty `wcp-logs` folder) in the radio; see [switches-and-logs.md](switches-and-logs.md).

| What you see | What to do |
|---|---|
| No **RCD330 AIR** on the phone | Restart the radio and try within 5 minutes. `wcp-logs/usb.txt` should list the dongle; `wcp.log` says "no supported dongle" if its ID is not known |
| Pairs, but CarPlay never opens | Collect `wcp-logs`: `wcp.log` shows how far the set-up got |
| "Could not connect" | Restart the radio. If it repeats, collect `wcp-logs` |
| The radio restarts or freezes with the dongle in | Unplug the dongle. After three failed starts the radio turns wireless off by itself |
| "Loading USB…" keeps coming back, or the dongle is slow to appear | The dongle still has its virtual CD: turn it off with rtl-nocd ([dongles.md](dongles.md#the-virtual-cd-turn-it-off-before-use)) |
| A USB stick or SD card is not seen | Put `wcp-hotplug-off` on the other card, or restart with the dongle in from the start |
| You want stock CarPlay back | An empty `wcp-off` file on a card, then restart the radio. `wcp-on` turns it back on |

When reporting a problem, send the `wcp-logs` folder, but delete `wifi.txt` from it: it holds the access point's
password.
