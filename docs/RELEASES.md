# Release notes

One entry per published firmware, newest first. Each entry is also the body of
its GitHub release (seraphire/magicmaker), so write it for the people who own
a reader, not for us.

## 2.0.6 (24 December 2026)

MagicMaker 2.0.6: a reader that stops noticing taps now fixes itself. Installs over the air on units running 2.0.0 or later.

### Taps keep working
- After a day or more of running, the card reader inside could lose its settings. The glow then breathed very slowly and taps did nothing until the unit was unplugged. The reader is now checked every couple of seconds and set up again if that happens.
- The glow keeps its own time: one breath is about 6 seconds, whatever else the unit is doing.

### Restarting from the page
- Restarting from the settings page is now a clean restart. It used to end in a crash; the unit came back anyway.

## 2.0.5 (17 December 2026)

MagicMaker 2.0.5: Walt's new start-up lines, check-ins you can switch from the page, and calendars you can edit. Installs over the air on units running 2.0.0 or later.

### Walt says hello
- After "Welcome to MagicMaker", Walt now tells you he's getting connected, and says he's all set once the reader has finished its start-up checks and is ready for taps. This replaces "All systems are fully operational". There are several takes of each, picked at random. If the reader can't get online, it doesn't claim to be all set.

### Check-ins
- The reader can send a short daily check-in to the person who keeps a calendar it follows: its firmware version, whether it needs help, how full its storage is and which sound pack it has. Never names, bands or dates.
- **Advanced > Check-ins** now has an on/off switch, and says where check-ins go and when the last one was sent. Until now this was only reachable with a cable.
- Each calendar on the **Occasions** tab now has its own "Send check-ins" choice, separate from "add people here". A dates-only calendar can receive check-ins without being allowed to change your household. Calendars that already add people keep working as before.

### Edit a calendar you follow
- Calendars now have an **Edit** button: change the name, address, what it is allowed to do, check-ins and priority without forgetting it and subscribing again.

## 2.0.4 (14 December 2026)

MagicMaker 2.0.4: clean speech right after switching on. Installs over the air on units running 2.0.0 or later.

### No more stutter after power-on
- Each clip is now loaded into memory before it plays, and the speaker keeps a longer buffer, so background work can't interrupt a sentence. If a sound ever does run short, you hear a brief silence instead of a repeating stutter.
- Checking for new sounds no longer gets in the way of playback: it waits for a clip to finish before touching storage.
- Start-up is quicker. At power-on the reader now only checks whether its sound packs have changed (about 25 to 35 seconds instead of about a minute). The full check of every file runs once, about 10 minutes later.

### Tapping while it starts up
- A tap in the first half-minute or so, before the reader is ready, gets three red blinks and a short two-note tone instead of silence. Tap again once it's ready.

### Easier-to-see sparkle
- When the reader has something waiting for a tap, it now twinkles like it does at start-up: white flashes that melt into your chosen idle colour and fade slowly.

### For troubleshooting
- The reader keeps its own log from the moment it switches on. Open http://magic.local/api/log (use your reader's name) on the same network to see it, without a cable.

## 2.0.3 (10 December 2026)

MagicMaker 2.0.3: steadier on weaker power supplies, and easier Wi-Fi setup. Installs over the air on units running 2.0.0 or later. Nothing else about the reader changes.

### Steadier start-up
- Wi-Fi now starts at a lower transmit power and steps up to full power over the first second, so range is the same once it is running.
- The setup network (the one you join after "release the button") stays at a lower power. Your phone is in the same room, so it doesn't need full power.
- While Wi-Fi starts, the lights stay dark and then fade back in, and sounds wait until a couple of seconds after it has started. The lights, the speaker and the radio no longer draw their peaks at the same moment.
- Why: a reader on a weaker supply could restart the moment the setup network came up and it began to say the web address. On our test reader this happened every time in setup mode, even from a computer's USB port. With 2.0.3 it did not happen once.

### Setup prompts
- In setup, the "visit 192.168.4.1" reminder now leaves about 15 seconds of quiet between repeats. Before, the repeats came almost back to back.

### Wi-Fi network name
- The network name no longer has to match the router's capitals. Type "home wifi" and the reader joins "Home WiFi", and saves it the way the router spells it. Stray spaces at either end are ignored too.
- If two nearby networks differ only in capitals, the reader joins exactly what was typed, as before.

### If you build your own
- Fit a **1000 µF low-ESR electrolytic capacitor (10 V or higher)** across 5 V and ground at the power star point, where the LED strip is fed. It covers the short current burst of a Wi-Fi transmit, which no supply rating fixes. With a smaller one, a weaker supply such as a fast-charge brick can restart the reader.
- The firmware changes above make a unit more tolerant, but they do not replace the capacitor.

## 2.0.2 (9 December 2026)

MagicMaker 2.0.2: a new look for the settings pages. Installs over the air on units running 2.0.0 or 2.0.1. Only the pages changed; the reader's behaviour is the same as 2.0.1.

### Aura look
- Light mode is a soft daylight aura with golden motes drifting up behind the cards and faint rays of light that turn and fade one at a time.
- Dark mode is a night sky with twinkling stars and the odd shooting star.
- Everything still works offline; nothing is loaded from the internet. Motion stops if your phone or iPad has Reduce Motion turned on.

### Today page
- A new first tab shows what's coming up next with its countdown, and a big Play button for every band, plus "Play here" to hear it on your phone.

### Trip and occasions
- The trip is now edited on its own card under Occasions, and the Trip tab is gone. With no trip planned, the card offers "+ Plan a trip".
- Adding an occasion and the calendars you follow sit behind buttons at the top, so the list comes first.
- "Count down from" and "Afterwards" are plain choices (3 weeks before, a week after...) instead of numbers of days.

## 2.0.1 (9 December 2026)

MagicMaker 2.0.1: bug fixes and speed. Installs over the air on units running 2.0.0.

### Faster taps
- A tap now answers in about 0.3 to 0.5 s; it used to take 2.5 to 4.5 s. Choosing the line had re-read the whole calendar for every occasion, and re-read each voice's clip folder for every clip. Both are now read once.
- The Occasions page loads in under 0.1 s (it took about 2.5 s).
- Wi-Fi power saving is off. The reader runs on mains power, and power saving made it miss replies, which stalled pages for over a second.

### Lights
- The audio-driven pulse follows the voice: it brightens on each word and dips between them, never below 10%. It used to look like a solid colour.
- The "something is waiting" sparkle is easier to see: several soft white sparks that fade in and out.

### Countdowns
- A date months away no longer beats one that's near. Far-off dates (over 90 days) build up their chance more slowly and cap at 30%.
- Subscribing to a calendar fetches its dates straight away, instead of at the next scheduled check.
- Subscribing no longer fails when the short name you type differs from the calendar's own id.

### Updates and storage
- The one-time birthday change (counting down all year) now waits until a new update has proved itself, so a rollback lands on untouched data. Rehearsed on a bench unit: a failing update rolled back with its data unchanged.
- The storage report recognises the 1.5.0 files whether they're .wav or .mp3, and only reports the 2.0 file layout once those files are really on the reader.

### Phones
- Buttons and fields are full-size touch targets, text fields no longer make iOS zoom in, and the tab bar shows when there are more tabs to scroll to.

## 2.0.0 (5 December 2026)

MagicMaker 2.0.0: the V2 firmware. Installs over the air on units running 1.5.0; the 1.5.0 audio stays in place until you remove it from Storage > Tidy up.

### Highlights
- The settings pages are built into the firmware, so they work even when the storage is empty or being updated.
- Audio packs: voices and sets install from a pack manifest and keep themselves up to date. The Packs view shows what each pack uses, with Fetch missing and Clean up storage.
- Occasions: your own dates plus subscribed calendars, with countdowns announced at milestones. Birthdays come from the People list.
- Per-band settings, plus "Play here" to preview what a tap would choose.
- "Check for updates now" for packs, calendars and firmware.

### Safer updates
- A new firmware is kept only after it has reached its update server. If it can't, it rolls back on its own.
- If audio is missing, it falls back to a chime and a few built-in prompts, including one that asks for help.
- "Remove 1.5.0 files" frees the old audio once 2.0 is confirmed. It is the end of rolling back to 1.5.0, and the page says so before you press it.
