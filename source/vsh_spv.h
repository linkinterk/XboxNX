/*
 * XboxNX — v0.21.0: un vertex program del NV2A a un vertex shader SPIR-V.
 */
#ifndef XBOXNX_VSH_SPV_H
#define XBOXNX_VSH_SPV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "vsh/nv2a_vsh_disassembler.h"

/* El módulo SPIR-V del programa (con malloc; bytes en *len). in_mask: las
 * entradas que usa, que llegan empaquetadas en el orden de sus bits; consts:
 * cuántas constantes hay que subir. NULL: no se puede (lo hace la CPU). */
uint32_t *vsh_spv(const Nv2aVshProgram *p, size_t *len, uint16_t *in_mask, unsigned *consts);

#endif
