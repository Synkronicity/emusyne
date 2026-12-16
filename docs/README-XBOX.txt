Hi there, thanks for trying Emusyne XBox
----------------------------------------
LLE - Low Level Emulation, emulates the hardware and software like a real XBox.
HLE - High Level Emulation, replaces some functionality with that of your OS. Generally (but not always) faster and less accurate.

Emusyne's XBox core is LLE, which means that unlike HLE emulators such as HakuX, all of the hardware and software is emulated at a low level. Doing this at a good speed is my primary differentiation, although I've also increased the accuracy of some areas of emulation such as audio. I know this can still use work and your feedback is welcome.

One note, uncapped is the default timing mode, because it's fastest and has great compatibility. It takes a powerful machine to run the LLE timing mode without any sound breaks. Uncapped still emulates all of the same hardware at a low level. The only difference is timing: the CPU isn't held to 733MHz, and things like interrupts are a little bit looser. Picture it as an xbox which has a more modern CPU that can run faster (and sometimes slower) but is in every other way still an xbox. Why uncapped or paced modes? Well, this makes CPU emulation a bit easier (and thus faster), and ALSO, makes it so there's no sound hitches. Some games like Thief 3 or Riddick also benefit from increased FPS over what the console could provide.

Thanks
------
https://github.com/Triticum0 has gone through almost the entire XBox library, and reported compatibility issues for me to fix, that xemu then also fixed many of! Thanks!

https://github.com/Synkronicity . They dumped a BUNCH of info on the APU in Discord when I was just getting started on it, which helped a lot. They also did testing and are contributing Symphony, a high-fidelity HLE DSP replacement for performance-sensitive users like on dual or triple-core CPUs.

xemu project - My emulator wouldn't be where it is without this awesome trailblazer. Thanks xemu!

The xbox community in general - open-source kernel replacements, BIOS, dev kits, and more provided so much helpful documentation, thank you!

Thanks also to pr0phet on Discord for Android testing, and the r/emudev Discord for helping me learn emulation and being a great community.

Acknowledgements
----------------
These open-source projects and their authors were a great help in making the XBox core:

* xemu (https://github.com/xemu-project/xemu): years of work on how the XBox behaves, and a great reference
* Cromwell and the Xbox Linux project (https://github.com/XboxDev/cromwell): how to bring up the hardware, and how the EEPROM works
* nxdk and pbkit (https://github.com/XboxDev/nxdk): our dashboard and our hardware tests are built with it
* nxdk_pgraph_tests (https://github.com/abaire/nxdk_pgraph_tests): GPU tests with results from real consoles
* envytools (https://github.com/envytools/envytools) and nouveau (https://nouveau.freedesktop.org): documentation of NVidia's GPUs
* XboxDevWiki (https://xboxdevwiki.net): documentation of nearly everything else
* Symphony, by Synkronicity (https://github.com/Synkronicity): good XBox sound for lower-end users, and help with the audio DSPs
* Freeverb, by Jezar at Dreampoint: the reverb design Symphony uses

But why another XBox Emulator?
------------------------------
Two reasons!

1. Because I wanted to. Every emulator in emusyne has been made for my own learning and enjoyment, same as XBox.
2. To bring XBox emulation forward. Forks of xemu like hakuX are cool, but trade accuracy for speed. I had a vision for how a PC and XBox could be emulated, low-level, faster, and I realized it.

Minimum system requiements
--------------------------
Steam Deck: 100%+ speed for all tested games.

Apple-Silicon MacOS: 150+% speed for all tested games on M4, I expect M1 and up will be fine.

Android: Still working on this port some, it's getting there. I only have a Quest 3 to test with, it might run fine on modern Android chipsets, I have no real way to tell yet though.

Windows:
We've tested on a Kaby Lake dual-core with built-in iGPU and gotten some good results (DSP off due to dual core). It takes a bit of tinkering and may not be perfect on all games.

We've tested on my Ryzen PRO 4650U 15W laptop chip from 2020 with iGPU, everything runs 100+% speed.

Many PCs can run XBox games with this, but it likely won't run on super old or low-spec potatoes. If you have a low-spec potato please definitely let me know how it goes!

qcow2/XEmu HDD import
---------------------
A qcow2 or valid XBox HDD is NOT required to run Emusyne XBox. We ship our own open-source dash replacement and can build our own HDD image automatically. However, you MAY choose to use your xemu HDD .qcow2 if you want! BUT BE WARNED THIS IS IN BETA, MAKE A BACKUP FIRST!

BIOS
----
When you try launching an XBox game, you'll be prompted to select a BIOS directory. Only Complex BIOS 4627 has been extensively tested. You don't need to add an EEPROM file if you don't want, Emusyne will generate one for you automatically.

GUI config
----------
There's two GUI experiences, the "console" one and the "full GUI." Most people will want to stick with the "console" one. The "full GUI" one allows things like advanced setup and debugging with things like render inspector, texture inspector, etc. - in short, nothing most people need. And it's a lot more cluttered.

Oh, and if you're playing on a controller, start + select (or their equivalents on your controller) held for about half a second brings up the menu with all these options.

Performance - DSP
-----------
For slower computers, specifically dual-core ones, the option to disable DSP is provided, and enabled by default. This removes some audio effects and changes the way some games sound. It's really only for low-end hardware, you should generally leave these on, as even on Steam Deck with its fairly slow 4-core CPU it doesn't detract form the overall frame-rate. However, to do the XBox in LLE quickly, a lot of work needs to be done in parallel, and 2 physical cores just doesn't get the job done as well. Perhaps if you have some kind of high-end dual-core processor you can try with these on if you want.

Performance - timing mode
-----------
TL;DR: There are 3 timing modes. Uncapped is the default and best experience for most. If you have mid to high-end hardware you can try LLE, it's more accurate, but it may reduce FPS on some games (to realistic XBox levels) as well as cause audio crackles.

Long version: you'll likely run in "uncapped" mode - the default. This mode keeps all of the low-level emulation that Emusyne already does, but it runs on real time instead of counting out every cycle of a 733MHz CPU. This is less work for the CPU emulation, so it can run faster than LLE mode. It also means that the CPU is free to run slower or faster than the 733MHz XBox processor. When it's running slower, audio won't suffer, and it can run several times real XBox CPU speed. It's also a lot less work for the emulator to do it this way, and it leads to smooth audio and video. It even improves FPS in some games: Riddick stays at a locked 60fps on most platforms, Thief 3 gets >30fps pretty easily, and other improvements.

So to recap, the available timing modes are:

* LLE - the most accurate mode, simulates everything as if on a 733 MHz CPU XBox. Works great on mid-to-high-end hardware.

* hybrid/uncapped (the default) - the smoothest mode, allows CPU to run any speed you're capable of. Everything is still done through low-level emulation (LLE), but the CPU is uncapped and things like interrupt timing are a little bit looser.

* hybrid/paced - attempts to pace uncapped mode to about 733MHz. This needs more work and your mileage may vary. Honestly I've been focused on systems that can either run LLE fine, and systems that need uncapped. I haven't given this "middle-of-the-road" mode much elbow grease yet.

Performance - less than 16GB RAM or slow HDD
-----------
Sometimes, loading from a slow HDD can cause stutters in emulation, even in uncapped. To fight this, we default to load a whole XISO into RAM during boot. This process only takes a few seconds on a good SSD, but can take a few minutes on a slow HDD. The XBox HDD is also loaded for this reason, but sparsely (only the parts that take memory). If you have less than 16GB of RAM, you may wish to adjust these settings.

AI disclosure
-------------
Emusyne's emulator cores are entirely original, written over the past 8 years. With that said, LLMs were used in the creation of some recent cores, with details here: https://raddad772.github.io/2026/09/28/stance_on_ai_and_emusyne.html
