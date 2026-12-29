// DMX / RDM over the network (Art-Net 4, sACN E1.31) for the fleet master. Contract: docs/DMX_RDM_INTERFACE.md.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "board.h"
#include "model.h"

// Jack status as RDM sensor value (and in the STATUS record, 4 bits per jack)
enum RdmJack : uint8_t { RJ_NOPLUG = 0, RJ_MATCH = 1, RJ_OPEN = 2, RJ_SHORT = 3, RJ_FIRED = 4, RJ_UNKNOWN = 5 };
static inline uint8_t rdm_jack_code(uint8_t cls)
{
    switch (cls) {
        case C_NOPLUG: return RJ_NOPLUG;
        case C_MATCH: return RJ_MATCH;
        case C_OPEN: return RJ_OPEN;
        case C_SHORT: return RJ_SHORT;
        default: return RJ_UNKNOWN;
    }
}

// Fleet nodes as the master knows them (mesh.cpp, from the STATUS records)
struct MeshNodeBrief {
    uint8_t num;
    bool present;       // heard within 3.5 s
    bool status_ok;     // this master has its STATUS (else dmx_addr may be unknown: not used for DMX yet)
    uint16_t dmx_addr;  // 0 = unknown (older firmware): default address
    uint32_t devid;     // RDM device id (last 4 bytes of the birth serial)
};
struct MeshNodeInfo {  // one node in full (RDM answers)
    uint8_t num;
    bool present;
    uint8_t state;      // 0 BOOT, 1 SAFE, 2 ARMED, 3 FAULT
    uint8_t flags;      // LIVE_* bits
    int8_t temp;
    uint16_t vsys_mv, vfire_mv;
    uint16_t dmx_addr;
    uint8_t anom_n;
    uint8_t jcode[NCH];  // RdmJack
    char name[16];
    char build[8];
};
bool mesh_is_master(void);
int mesh_node_list(MeshNodeBrief *out, int max);  // master only (else 0); not from the mesh task
bool mesh_node_info(uint8_t num, MeshNodeInfo *out);
void mesh_cmd_load(int *bodies_busy, int *disp_free);  // master: commands with undelivered targets, free slots

static const int DMX_FOOTPRINT = 26;    // safety, key, J1..J24
static const int DMX_ADDR_MAX = 512 - DMX_FOOTPRINT + 1;  // 487
static const int DMX_NODE_MAX = 99;
static const uint16_t RDM_MFR_ID = 0x7FF0;  // ESTA prototype range
static const uint16_t RDM_MODEL_ID = 0x0001;
static inline uint16_t dmx_default_address(int num)
{
    int a = 1 + (num - 1) * DMX_FOOTPRINT;
    return (uint16_t)(num >= 1 && a <= DMX_ADDR_MAX ? a : 0);
}

void dmx_init(void);                               // load the settings (show/bench builds)
void dmx_poll(void);                               // console task, every few ms: start/stop, timeouts, fire commands
uint16_t dmx_start_address(void);                  // this node's start address (set or default; 0 = none)
bool dmx_fire_text_valid(const char *t);           // "<n>:<hex> ..." (text after "dmxfire ")
bool dmx_fire_token(const char *tok, uint8_t *node, uint32_t *mask);  // one "<n>:<hex>"
bool dmx_cfg_text_valid(const char *t);            // "on" | "off" | "universe <artnet> <sacn>" | "addr <1..487|0>"
bool dmx_cfg_apply(const char *t, char *msg, size_t n);
void dmx_status(char *out, size_t n);              // one line for USB "dmx"
