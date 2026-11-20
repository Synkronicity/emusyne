Hi there, thanks for trying Emusyne XBox beta, by raddad772
----------------------------------------------
Emusyne's XBox core is LLE, which means that unlike HLE emulators such as HakuX, all of the hardware and software is emulated at a low level. Doing this at a good speed is my primary differentiation, although I've also increased the accuracy of some areas of emulation such as audio. I know this can still use work and your feedback is welcome.

qcow2/XEmu HDD import
---------------------
A qcow2 or valid XBox HDD is NOT required to run Emusyne XBox. We ship with us a tiny open-source dash replacement and can build our own HDD image automatically. However, you MAY natively use your xemu HDD image if you have one. BEWARE THIS SUPPORT IS IN BETA and YOU SHOULD MAKE A BACK-UP COPY FIRST. Do not come to me upset if Emusyne corrupts it!

BIOS
----
When you try launching an XBox game, you'll be prompted to select a BIOS directory. Only Complex BIOS 4627 has been extensively tested. You don't need to add an EEPROM file if you don't want, Emusyne will generate one for you automatically.

GUI config
----------
There's two GUI experiences, the "console" one and the "full GUI." Most people will want to stick with the "console" one. The "full GUI" one allows things like advanced setup and debugging with things like render inspector, texture inspector, etc. - in short, nothing most people need. And it's a lot more cluttered.

Speaking of that. The Linux release on Steam Deck gets most of the 73 games I test running full-speed no problem! Emusyne is also Mac Silicon-first, and this Windows PC test is likely going to have some problems.

Oh, and if you're playing on a controller, start + select (or their equivalents on your controller) for 3 seconds held brings up the menu with all these options.

Performance - DSP
-----------
For slower computers, specifically dual-core ones, the option to disable DSP is provided, and enabled by default. This removes some audio effects and changes the way some games sound. It's really only for low-end hardware, you should generally leave these on, as even on Steam Deck with its fairly slow 4-core CPU it doesn't detract form the overall frame-rate. However, to do the XBox in LLE quickly, a lot of work needs to be done in parallel, and 2 physical cores just doesn't get the job done as well. Perhaps if you have some kind of high-end dual-core processor you can try with these on if you want.

Performance - timing mode
-----------
TL;DR: There are 3 timing modes. Uncapped is the default and best experience for most. If you have mid to high-end hardware you can try LLE, it's more accurate, but it may reduce FPS on some games (to realistic XBox levels) as well as cause audio crackles.

Long version: you'll likely run in "uncapped" mode - the default. This mode keeps all of the low-level emulation that Emusyne already does, but moves its timing to a high-level method, so it's using real CPU time instead of emulated 733MHz CPU time. This means the CPU is free to run slower or faster than the 733MHz XBox processor. That means that when it's running slower, audio won't suffer, and it can run several times real XBox CPU speed. It's also a lot less work for the emulator to do it this way, and it leads to smooth audio and video. It even improves FPS in some games: Riddick stays at a locked 60fps on most platforms, Thief 3 gets >30fps pretty easily, and other improvements.

So to recap, the available timing modes are:

* LLE - the most accurate mode, simulates everything as if on a 733 MHz CPU XBox. Works great on mid-to-high-end hardware.

* hybrid/uncapped (the default) - the smoothest mode, allows CPU to run any speed you're capable of. Everything except for timing is still done through low-level emulation.

* hybrid/paced - attempts to pace uncapped mode to about 733MHz. This needs more work and your mileage may vary. Honestly I've been focused on systems that can either run LLE fine, and systems that ened uncapped. I haven't given this "middle-of-the-road" mode much elbow grease yet.

Performance - less than 16GB RAM or slow HDD
-----------
Sometimes, loading from a slow HDD can cause stutters in emulation, even in uncapped. To fight this, we default to load a whole XISO into RAM during boot. This process only takes a few seconds on a good SSD, but can take a few minutes on a slow HDD. The XBox HDD is also loaded for this reason, but sparsely (only the parts that take memory). If you have less than 16GB of RAM, you may wish to adjust these settings.

Sending feedback
----------------
This beta release automatically logs info about your system and runs to a file called perf_log.txt in the same directory as your settings: next to emusyne-gui.exe if you picked Portable the first time you ran it, or in %APPDATA%\emusyne-emu if you picked Installed. Please send it with any problem or performance reports.

AI disclosure
-------------
Emusyne's emulator cores are entirely original, written over the past 8 years. With that said, LLMs were used in the creation of some recent cores, with details here: https://raddad772.github.io/2026/09/28/stance_on_ai_and_emusyne.html
