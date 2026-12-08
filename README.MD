# Welcome to Emusyne

Emusyne is a rename of JSMooCh.

## What you're probably here for
If you're just here for an emulator to play on, check out Releases (coming soon). This file details some history and general compatibility and statuses.

## History

JSMooCh started as C ports of my JavaScript emulators from JSMoo. It has since then expanded into more emulators. It WAS not really meant for the public to use, despite having some fairly accurate and good cores, until the upcoming releases.

I also eventually ported to C++, because I missed features like basic templating. This made it a lot easier to do things like combine my ARM7TDMI/ARM946ES cores into one and cache them without a BUNCH of duplicated code.

There is a fairly heavy emphasis on debugging, with cores offering different features as they make sense for a platform.

emusyne-gui is the front-end GUI app.
emusyne-lib is the C11 library of emulators, agnostic to front-end.
emusyne-tests are some tests for emusyne-lib
emusyne-headless is headless test harness
emusyne-vulkan is a middleware where the 3d hardware renderers live.
emusyne-android is the android build
emusyne-frontend is some shared disk loading type stuff
emusyne-host is some shared and similar code such as virtual machine interfaces for all the different platforms

## But does it run DOOM?
Yes, actually, many times over: on GBA, PlayStation 1, 32x, PC, Mac Quadra, Dreamcast, and XBox (Doom 3 is the only Doom I've tried there though). I'm sure there's a homebrew port that would run on the NDS core.

## Who is this for?
People who want to play games! And also, people who want to understand how they work and write new games.
All cores have a focus on accuracy, though a few (NDS!) don't really reach it very well. Most cores are not *THE* most-accurate emulators out there, but most should be useful. I have some neat debug views that may be helpful.

I have an upcoming focus on the debugging tools to make them MORE useful. Source views, struct inspection, stack following, and much better disassembly views and general debugging features are planned.

## emusyne-gui progress
emusyne-gui is ugly and functional. Ish. There's two interfaces: The default "console" retroarch-style one, and the "full GUI" which has the advanced debugging and configuration. 

It really does need a lot of work, though.

It DOES have support for compiling with less or even only one core, to make single-system builds.

## emusyne-lib/core progress
All of the emulator cores share a common interface based around describing the phyiscal I/O needed.

The emulators are not all the fastest. The emphasis has been on making them fast enough for me (on my AMD Ryzen PRO 4650U and later on my Macbook Air M4) while also being very accurate and easy to understand. With that said, many of them are not total slouches in speed either, it just wasn't the emphasis.

"Fast enough" depends on the core. On my MacBook Air M4, NDS runs at ~150-200FPS depending on the 3d scene. Sega Genesis around 270FPS, GBA around 700FPS. It's all tradeoffs made usually toward accuracy in the cores. Here's a core-by-core progress list with some screenshots.

The TL;DR is that here are the cores I recommend for actual play instead of just curiosity:
Dreamcast, XBox, PC-LLE, Casio PV-1000, Cosmac VIP/Chip8, GameBoy/Color, GBA, NDS at your own peril, NES, NeoGeo AES, NeoGeo Pocket/Color, Sega Master System/Game Gear, Sega Genesis/32X, TurboGraFX-16/SuperGraFX/CD, and PS1.

A note on compatibility notes - I used LLM for automated compatibility reports, and to find trouble games to troubleshoot. There's more info linked at the bottom of this README on project AI usage. So here's a glossary:

PLAYS - automated testing was able to nudge it into gameplay with some button mashing
STATIC - the game boots, but didn't get into gameplay. Not due to bugs but rather LLM not getting there. Or it's like a visual novel or something else pretty static. So it still boots and probably works.
NO-BOOT, CRASH, etc. should be self-evident.

So...
93.5% DMG (57.5% play) means 93.5% boot, 57.5% of which were nudged into gameplay by the automated button mashes, for the DMG.

## Apple IIe
![Apple IIe game](images/apple2_1.png "Apple IIe game")![Apple IIe game](images/apple2_2.png "Apple IIe game")

Boots to BASIC. Has Disc Drive support, and Mockingboard is coming soon. Honestly I stopped when I got Oregon Trail working well, I should come back. 

## Atari 2600
![Atari 2600 game](images/a2600_1.png "Atari 2600 game")![Atari 2600 game](images/a2600_2.png "Atari 2600 game")

You can play some games! Kinda! Not a great core really.

## Commodore 64
![C64 game](images/c64_1.png "C64 game")![C64 game](images/c64_2.png "C64 game")

Boots the BIOS to BASIC, and you can do some BASIC stuff. I've managed to get a few games in .prg format to run. I've not implemented a lot of hardware yet.

To run a .PRG, do file...load with it. Then after it boots to BASIC, click the "Load selected file" button in the "Core Options" window. Now type run then enter.

## Casio PV-1000
![PV-1000 game](images/pv1000_1.png "PV-1000 game")![PV-1000 game](images/pv1000_2.png "PV-1000 game")![PV-1000 game](images/pv1000_3.png "PV-1000 game")

Works with all games!

## Cosmac VIP
![Cosmac VIP game](images/cosmac_vip_1.png "DMG game")![Cosmac VIP game](images/cosmac_vip_2.png "Cosmac VIP game")

Works great! Also sideloads chip8 programs great!

## Dreamcast
![Dreamcast game](images/dc1.png "Dreamcast game")![Dreamcast game](images/dc2.png "Dreamcast game")![Dreamcast game](images/dc3.png "Dreamcast game")

I wouldn't call the core mature, but it works across all the platforms, and fairly fast, and fairly accurately. I'm sure there's games I didn't try that have issues, my testing corpus is only 128 games.

## Galaksija
The Yugoslavian microcomputer from the 80's! Boots and displays properly. Not really tested beyond that, since I don't speak the language. It lacks tape support too.

## GameBoy/Color
![DMG game](images/dmg1.png "DMG game")![DMG game](images/dmg2.png "DMG game")![DMG game](images/dmg3.png "DMG game")

![GBC game](images/gbc1.png "GBC game")![GBC game](images/gbc2.png "GBC game")![GBC game](images/gbc3.png "GBC game")

Compatibility report lists 93.5% DMG (57.5% play), 95.1% GBC (69.5% play).

## GameBoy Advance
![GBA game](images/gba1.png "GBA game")![GBA game](images/gba2.png "GBA game")![GBA game](images/gba3.png "GBA game")![GBA game](images/gba4.png "GBA game")

A FAIRLY competent core! 99.3% (93% play) compatibility!

### Known Issues
- no sun sensor

## Genesis/MegaDrive/32X
![Genesis game](images/gen1.png "Genesis game")![Genesis game](images/gen2.png "Genesis game")![Genesis game](images/gen3.png "Genesis game")

Runs all commerical 32X games. Some few have graphical issues still. 97.9% (75.1% play) compatibility! Also, for low-level timing of the CPU and graphics, this is likely the most accurate emulator available at release. Specifically I did some LLM-assisted research on CPU bus controller and timings under contention, among other things.

## IBM PC, 8086-486
![PC game](images/pc1.png "PC game")![PC game](images/pc2.png "PC game")

There is support for this, but setup is...not the best, now. I also haven't kept up with testing older configurations as I've done newer ones and added XBox support. You can try it, it's accurate and decent, but it's very much poorly documented for now. You're likely to need to open some Issues on it. But if there's a response to it and people want to use it, I will likely expand it!

### IBM PC, Pentium I-III, HW-accelerated Glide, and GeForce3
Mostly in the same spot as "IBM PC," but a few notable things:

1) I've only really tested Windows 98SE, not XP yet
2) I've only tested a few 3d games (and a bunch of GeForce3 demos): Deus Ex, Turok, and System Shock 2
3) There is hardware-accelerated Glide support, as well as hardware-accelerated GeForce3 support (just install the latest drivers from nVidia after confguring it!), back-ported and RE'd from the XBox work. This needs a lot more testing as well
4) This is possibly the fastest LLE-focused PC emulator out there BY SOME METRICS. Especially in uncapped or paced modes, I can often achieve 1-2GHz gameplay on my Macbook Air M4. On PC it's similar on my Ryzen PRO 4650U 15W laptop chip. I'm considering if I should expand it, do later GeForce versions, do multi-core, etc...

## Mac Classic & Quadra
I really only worked on this as far as I did to boot Doom out of curiosity! It can kinda emulate a Mac Classic 512k and a Quadra 700. However you may need external tools to make a compatible HDD, which I may not even have provided in this repo. So uhh...if you really want this to work, maybe open an Issue requesting more work on the UI etc.

## Microsoft XBox
![XBox game](images/xbox1.png "XBox game")![XBox game](images/xbox2.png "XBox game")![XBox game](images/xbox3.png "XBox game")![XBox game](images/xbox4.png "XBox game")

This core is LLE-focused. Although uncapped (the default) mode uses a hybrid-HLE timing model that lets the CPU run as fast as it can, all the low-level hardware, OS, etc. is being emulated at a low level. I've managed to achieve what I believe is a speed comparable to or exceeding HLE emulators on many platforms while also pushing forward accuracy. On my MacBook Air M4, all games run 150+% speed, and on my Ryzen PRO 4650U 15W laptop chip, all games run 150+% speed. I've also got it running at least some games full-speed on a Kaby Lake dual-core tester's computer.

It runs all games I've tested 100+% speed on Steam Deck as well. Not sure how to get that out to people yet but I'm working on it...

If you have a particularly powerful system, you can use the LLE timing mode.

However, it needs a bunch of testing on other games and platforms. I've tried to make setup as painless as possible, you mostly just need the BIOS and can convert a Xemu hard disk if you want, or use a default-created one. Check out docs/README-XBOX.txt for more info.

## NES
![NES game](images/nes1.png "NES game")![NES game](images/nes2.png "NES game")![NES game](images/nes3.png "NES game")

Pretty good compatability, with sound. Supports save states.

### Known issues
- MMC5 support is incomplete/bad
- Sound sweep could be better, mostly doesn't affect most games

## Nintendo DS
![NDS game](images/nds1.png "NDS game")![NDS game](images/nds2.png "NDS game")![NDS game](images/nds3.png "NDS game")

Plays roughly 40-60%? of the library fine? There's tons of accuracy issues with it, but I'm fairly happy with it for now.

### Known issues
- Rendering inaccuracies. Games still look good! Wireframe polys unsupported, anti-aliasing unsupported, fog table...
- Various game issues, and plenty of them

## NeoGeo
![NeoGeo game](images/neogeo1.png "NeoGeo game")![NeoGeo game](images/neogeo2.png "NeoGeo game")![NeoGeo game](images/neogeo3.png "NeoGeo game")

Plays a bunch of AES games well. Sound is WIP, graphical glitches present here and there. Only supports the single-file Geolith ROM format for now.

## NeoGeo Pocket/Color
![NeoGeo Pocket Color game](images/ngp1.png "NeoGeo Pocket Color game")![NeoGeo Pocket Color game](images/ngp2.png "NeoGeo Pocket Color game")![NeoGeo Pocket Color game](images/ngp3.png "NeoGeo Pocket Color game")

Seemingly can play every game!

## Master System/Game Gear/SG1000
![SMS game](images/sms1.png "SMS game")![SMS game](images/sms2.png "SMS game")![SMS game](images/sms3.png "SMS game")

![GG game](images/gg1.png "GG game")![GG game](images/gg2.png "GG game")![GG game](images/gg3.png "GG game")

93.2% GG (69.8% play), 100% SMS (89.9% in-game). I may not have the most complete testing sets though

## PlayStation 1
![PS1 game](images/ps1_1.png "PS1 game")![PS1 game](images/ps1_2.png "PS1 game")![PS1 game](images/ps1_3.png "PS1 game")![PS1 game](images/ps1_4.png "PS1 game")![PS1 game](images/ps1_5.png "PS1 game")

114/114 work well. I combined a few internet top 100 lists to get my testing corpus.

## Super NES
![SNES game](images/snes1.png "SNES game")![SNES game](images/snes2.png "SNES game")![SNES game](images/snes3.png "SNES game")

No enhancement chips are done! But 99.2% boot and render. No in-game test yet.

## TurboGraFX-16 & CD
![TG16 game](images/tg1.png "TG16 game")![TG16 game](images/tg2.png "TG16 game")![TG16 game](images/tg3.png "TG16 game")

Has lowest-level timing of any TG16 emulator I've seen the source to. But some of it is guesses...
Comaptability report for non-CD says 93.7% (68.8% play). CD I haven't run compat yet, but I plan to in the near future.

## ZX Spectrum
![ZX Spectrum game](images/zx1.png "ZX Spectrum Game")

Plays most? games fine, but not thoroughly tested. The only real thing that works at all is loading .tap file and doing the normal stuff to run it on ZX. This will automatically activate fast-load.

## Special Thanks

The following projects were of great help to us in making Emusyne:

- [Mir](https://github.com/vnmakarov/mir): used to recompile and optimize code for Dreamcast, XBox, PC, and XBox360 on various hosts
- Symphony (Synkronicity): good XBox sound for lower-end users and help with getting my audio DSPs up to snuff
- [clownacy-resampler](https://github.com/Clownacy/clownresampler): super easy and high-quality fast audio resampling
- [miniaudio](https://github.com/mackron/miniaudio): great easy-to-use multi-platform audio output library
- [Dear ImGUI](https://github.com/ocornut/imgui): our whole GUI is built on it

## Build status

Build instructions for macOS, Windows and Linux: [Building Emusyne](https://codeberg.org/raddad772/emusyne/wiki/Building)

## A note on AI use
https://raddad772.github.io/2026/09/28/stance_on_ai_and_emusyne.html

I may write a follow-up blog post on it in the future.

