void core::pvr_dma_init(u64 val)
{
    if (val & 1 & SB_PDEN)
        printf("\nPVR PALETTE DMA!?!?!?");
}

void core::pvr_dma_irq_trigger() {
    printf("\nPVR DMA IRQ TRIGGER!?");
}

void core::update_dma_trigger(u64 val) {
    printf("\nUPDATE HOLLY PALLETE DMA TRIGGER %lld", val);
    SB_PDTSEL = (val & 1);
}
