# Amenaughty

**A live performance instrument for breakcore, breakbeat, jungle and beat-mashing.** Firmware for the M-VAVE FM-1.

- **Built to be played live.** Every move stays on the grid, so you can be reckless.
- **No menu diving, no groovebox features.** One panel, immediate results.
- **Audio fidelity first,** with separate channels for your DAW.

The most difficult part of using Amenaughty should be choosing your breaks wisely.

## Play

| Control | What it does |
|---|---|
| **PLAY** | Start / stop |
| **White keys** (hold) | Stutters, rolls, stretch and echo |
| **K1 Variation** | Fills, swaps and flips in the pattern |
| **K2 Warp** | Stretches some hits, now and then an octave down |
| **K3 Candy** | Ear candy: bursts of mangled hits in place of the break. Higher is busier and faster |
| **K4 Kick** | A pumping kick on every beat, harder and more distorted higher up. With SEQ drums on, it sets the drum kit's kick |
| **ALGORITHM** | Choose the break |
| **PRESETS** | Step through your saved presets |
| **SELECT** | Tempo (hold **SEL** for fine steps) |
| **SEL + ALGORITHM** | Pitch the break down |
| **OCT− / OCT+** | Half time / double time, without changing pitch |
| **REC** | Freeze: repeat the last two bars, including Candy, Magic and your key presses |
| **HOME** | Back to the home screen; press again to reset Variation, Warp, Candy and Kick |

## White keys

Hold for stutters, rolls, gate, stretch and echo. One cuts the loop to **7/8**. They also work on the break that Mash is playing.

## Black keys

In order from the left.

| Key | What it does |
|---|---|
| **OP1–OP3** | Single hits |
| **OP4** (hold) | Triplet repeat |
| **OP5** (hold) | Candy solo |
| **OP6** (hold) | Lo-fi max |
| **PIT** (hold) | Feedback |
| **GLO** (hold) | Fill: fills, trills, flams and shuffles |
| **MONO** (hold) | Mash: a mix of all your breaks |
| **POLY** (hold) | Dub echo |
| **Last black key** (hold) | Mute the break, once the current hit has played |

## Buttons

- **ARP:** Autofill, automatic fills.
- **LFO:** Mixer. K1 break, K2 kick, K3 Candy, K4 Magic.
- **SEQ:** Drums. K1 Jungle, K2 DnB, K3 UKG (eight patterns each, one style at a time), K4 **Magic**, a percussion generator. Changes land on the next bar.
- **SEL** (tap repeatedly): tap tempo. It flashes with the beat.

## Presets

Press **SAVE** to open the list. A preset keeps the break and your sound settings. It never changes the tempo.

- **New:** choose **+ NEW PRESET** and press SAVE.
- **Replace:** press SAVE twice on a preset.
- **Delete:** press REC twice.
- **Reorder:** turn ALGORITHM.
- **Leave:** press HOME.

**Press stop before switching off**, so changes are written to memory. Removing or replacing a break also removes its presets.

## Effects pages

- **FX:** K1 Saturate, K2 Compress, K3 DJ filter, K4 Transient (sharper hits and a little sub boom).
- **ENV:** four-band EQ.
- **EDIT:** tap for MIDI and Bluetooth connections; hold to see processor use.

## Computer and MIDI

Amenaughty follows MIDI clock from USB, Bluetooth or the TRS input, and sends clock when you press PLAY on it. On your computer it currently appears as **AMENITY**.

USB recording has six channels (44.1 kHz). The kick's pumping is only in the full mix.

| Channels | Sound |
|---|---|
| 1–2 | Full mix |
| 3 | Break (mono) |
| 4 | Kick (mono) |
| 5–6 | Candy |

## Breaks

**Amen** and **Think** are built in, and there are four slots for your own.

To add your own, open the [breaks upload page](https://rybakatcha.github.io/Amenaughty/) in Chrome or Edge, with the FM-1 on USB and stopped. Installing a different firmware may erase your breaks, so keep your WAV files.

## Install

1. Open the **Actions** tab of this repository and run **Build and attest firmware**.
2. Download **packages** from the finished run and unzip it.
3. Install the `.fwsc` file with an installer that accepts your own file, such as The Firmware Hub.

## For developers

Clone with `git clone --recursive`. `sh build.sh --host` builds the desktop simulator and `sh tests/run_tests.sh` runs the tests. The sound engine is in `app/jungle/`, the controls and screen in `app/app.c`.

## Credits and licence

Based on **Amenity** by Presethead. Built on [fm1-base](https://github.com/charlesvestal/fm1-base) by Charles Vestal and felucca-bsp, from Felucca by Leo Kuroshita. SEA audio codec by Dani Biró. Not affiliated with M-VAVE.

The code is [GPL-3.0-only](LICENSE.md). `base/` is MPL-2.0 and the SEA codec is MIT.

The built-in breaks are **not** covered by the licence; all rights belong to their owners:

- **Amen, Brother**, The Winstons (1969)
- **Think (About It)**, Lyn Collins (1972)

Details are in [assets/third-party/](assets/third-party/).
