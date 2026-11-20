#pragma once

// NTFS needs each file marked sparse; the other hosts' filesystems need nothing.
void install_sparse_containers();
