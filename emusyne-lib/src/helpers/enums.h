#pragma once

namespace jsm {
	enum systems {
		DMG,
		GBC,
		NES,
		SNES,
		SG1000,
		SMS1,
		SMS2,
		GG,
		DREAMCAST,
		ZX_SPECTRUM_48K,
		ZX_SPECTRUM_128K,
		BBC_MICRO,
		GENESIS_USA,
		MEGADRIVE_PAL,
		GENESIS_JAP,
        SEGA_32X,
		PS1,
		ATARI2600,
		MAC128K,
		MAC512K,
		MACPLUS_1MB,
		APPLEIIe,
		GBA,
		NDS,
		GALAKSIJA,
		TURBOGRAFX16,
        COSMAC_VIP,
		COMMODORE64,
		CASIO_PV1000,
		NEOGEO_POCKET,
		NEOGEO_POCKET_COLOR,
		NEOGEO_AES,
		NEOGEO_MVS,
		TURBOGRAFX16_CD,
        TURBOGRAFX16_ARCADE_CD,
        SUPERGRAFX,
        MEGADRIVE_PAL_32X,
        SG1000_PAL,
        SMS1_PAL,
        SMS2_PAL,
        NES_PAL,
        COMMODORE64_PAL,
        PS1_PAL,
        SNES_PAL,
        ATARI2600_PAL,
        QUADRA700,
        POWERBOOK100,
        PC386,
        XBOX,
        PC_EARLY,
        XBOX360
	};

    constexpr bool pc_system(systems s) {
        return s == PC386 || s == PC_EARLY;
    }

    constexpr bool el1_system(systems s) {
        return pc_system(s) || s == XBOX || s == DREAMCAST || s == XBOX360;
    }

	enum regions {
		USA,
		JAPAN,
		EUROPE
	};

	enum display_kinds {
		LCD,
		CRT
	};
	enum display_standards {
		NTSC,
		PAL,
		NSTCJ
	};
};
