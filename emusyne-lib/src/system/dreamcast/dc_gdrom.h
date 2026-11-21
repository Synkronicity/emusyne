#pragma once

#include "helpers/int.h"
#include "helpers/cdrom_formats.h"

namespace DREAMCAST {
    struct core;
}

namespace DREAMCAST::GDROM {
    struct SPI_packet_cmd {
        u32 index{};
        union {
            u16 data_16[6];
            u8 data_8[12];
            union {
                struct {
                    u8 cc;
                    u8 prmtype : 1 ;
                    u8 expdtype : 3 ;
                    //	u8 datasel	: 4 ;
                    u8 other : 1 ; //"other" data. I guess that means SYNC/ECC/EDC ?
                    u8 data : 1 ; //user data. 2048 for mode1, 2048 for m2f1, 2324 for m2f2
                    u8 subh : 1 ; //8 bytes, mode2 subheader
                    u8 head : 1 ; //4 bytes, main CDROM header
                    u8 block[10];
                };

                struct {
                    u8 b[12]{};
                };
            } GDReadBlock{};
        };
    } ;


enum gd_states {
    gds_waitcmd,
    gds_procata,
    gds_waitpacket,
    gds_procpacket,
    gds_pio_send_data,
    gds_pio_get_data,
    gds_pio_end,
    gds_procpacketdone,

    gds_readsector_pio,
    gds_readsector_dma,
    gds_process_set_mode,
};

struct DRIVE {
    explicit DRIVE(DREAMCAST::core *parent);
    DREAMCAST::core *bus;

    void reset();
    void insert_disc(multi_file_set &mfs);
    void open_drive();
    void remove_disc();
    void close_drive();
    bool disc_inserted{};
    CDROM_DISC disc{};
    u64 read_io(u32 addr, u8 sz, bool *success);
    u64 read_io8(u32 addr, bool* success);
    void write_io(u32 addr, u8 sz, u64 val, bool *success);
    void write_io8(u32 addr, u64 val, bool *success);


    void clear_interrupt();
    void setdisc();
    void setstate(gd_states state);
    void enter_wait_packet();
    void enter_packet_done();
    void enter_pio_transfer();
    void enter_set_mode_store();
    void enter_read_sector_pio();
    void dma_start();
    void dma_complete_now();
    void do_dma_done();
    void do_dma_burst_done();
    void gd_dma_write(u32 dst, const u8 *src, u32 len);
    u32 read_user_offset(u32 ssz, u32 fad);
    union {
        struct {
            u32 : 1;
            u32 nIEN: 1;
        };
        u32 u{};
    } device_control{};

    union {
        struct {
            u32 CHECK : 1; // 1 = error occurred
            u32 NU: 1; // RESERVED
            u32 CORR: 1; // 1 = correctable error
            u32 DRQ: 1; // 1 when data transfer with host is possible (waiting?)
            u32 DSC : 1; // 1 means seek processing complete
            u32 DF: 1; // drive fault info
            u32 DRDY: 1; // 1 when response to ATA command is possible (waiting?)
            u32 BSY: 1; // 1 when command is accepted
        };
        u8 u{};
    } device_status{};

    union {
        struct {
            u8 lo;
            u8 hi;
        };
        u16 u{};
    } byte_count{};

    union {
        struct {
            u32 mode_value: 3;
            u32 transfer_mode: 5;
        };
        u32 u{};
    } sector_count{};

    u32 ata_cmd{};

    union {
        struct {
            u32 status : 4;
            u32 disc_format : 4;
        };
        u32 u{};
    } sector_number{};

    union {
        struct {
            u32 ILI: 1;
            u32 EOMF: 1;
            u32 ABORT: 1;
            u32 MCR: 1;
            u32 ERROR: 4;
        };
        u32 u{};
    } error{};

    u32 sns_asc{};
    u32 sns_ascq{};
    u32 sns_key{};

    u32 features{};
    u8 drive_sel{0xA0}; // ATA Drive/Head select, 0x5F7098: DEV + head. Reset = 0xA0, obsolete bits set.
    u32 cmd{};

    gd_states state{};

    struct {
        u32 playing{};
        u32 start_fad{}, end_fad{}, current_fad{}, repeats{};
        u32 sample_in_sector{}; // 0..587 within the current 2352-byte Red-Book sector
        u8 buf[2352]{};
        bool buf_valid{};
    } cdda{};

    void mix_cdda(i32 &out_l, i32 &out_r);

    // CD_READ 0x30/0x31: PIO or G1 GD-DMA
    struct {
        u32 start_sector{};
        u32 remaining_sectors{};
        u32 sector_size{2048};
    } read_params{};

    struct {
        bool still_sch{};
        u32 transferred{};
    } dma_done{};

    bool gdrom_fast_read{false};

    struct {
        bool active{};
        u32 base_fad{}, ssz{}, off{};
        u64 total_bytes{};
        u64 avail_bytes{};
        u64 drained_bytes{};
        bool kick_active{};
        u32 dma_dst{};
        u64 kick_want{}, kick_done{};
        bool still_sch{};
        u64 tick_id{};
    } stream{};
    void stream_start();
    void stream_tick();
    void stream_drain();
    void stream_cancel();

    struct {
        bool still_sch{};
    } disc_wait{};
    void disc_wait_poll();
    void arm_disc_wait();
    void cdda_prefetch();

    struct {
        union {
            struct {
                u32 CoD:1; //Bit 0 (CoD) : "0" indicates data and "1" indicates a command.
                u32 IO:1;  //Bit 1 (IO)  : "1" indicates transfer from device to host{}, and "0" from host to device.
                u32 any : 6;
            };
            u8 u{};
        };
    } interrupt_reason{};

    SPI_packet_cmd packet_cmd{};

    struct GDROM_PIOBUF {
        gd_states next_state{};
        u32 index{};
        u32 size{};
        u16 data[0x8000]{};
    } pio_buff{};
    u32 set_mode_word_ofs{};
private:
    void spi_pio_end(const u8* buffer, u32 len, gd_states next_state);
    void process_spi_cmd();
    void spi_set_mode();
    void spi_request_error();
    void spi_get_toc();
    void spi_cd_read();
    void spi_request_session();
    void spi_request_status();
    void spi_cd_play();
    void spi_get_subcode();
    void spi_cd_seek();
    void ATA_command();
};
}
