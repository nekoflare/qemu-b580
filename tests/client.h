// A client for the card that isn't QEMU: it speaks vfio-user as QEMU's
// vfio-user-pci does, so a test is there in milliseconds, and sees every
// access. It's the machine around the card: BARs, configuration space,
// memory the card can reach, and the MSI.
//
//   struct client *k = client_start(NULL);   // a card of the test's own
//   client_enable(k);                        // what any driver does first
//   u32 id = rd32(k, 0xd8c);
//   check(id == 0x05004000, "GMD_ID is %x", id);
//   return client_end(k);                    // 0 if every check held
//
// What the card said is in tmp/TEST-card.txt; client_said() looks there.
// Tests are run from the repository's folder. B580=PROGRAM is another card.
#pragma once
#include "../src/b580.h"
#include <sys/types.h>

struct client {
  /** The connection, for tests of the protocol itself. */
  int socket;
  /** The card's process; 0: it isn't ours. */
  pid_t card;
  char path[108];
  char said[256];
  /** BAR 2, video memory, as a CPU has it: straight, without a message. */
  u8 *vram;
  u64 bar2;
  /** The machine's memory from address 0 on: RAM bytes, which the card reaches once it's a bus master. */
  u8 *ram;
  /** An eventfd, which the card's MSI is written to. */
  int msi;
  u16 id;
};
#define RAM (256 * MIB)

/** Starts a card with these options (NULL-terminated, or NULL), and connects. */
struct client *client_start(const char *const *options);
/** To one that's there already, as QEMU does: version, regions, memory, the interrupt. */
struct client *client_connect(const char *path);
/** Only the process, or only the socket, for tests that do the rest themselves. */
struct client *client_card(const char *const *options);
bool client_dial(struct client *k);
/** The version, regions, memory and the interrupt, on a socket that's connected. */
void client_greet(struct client *k);
void client_hang_up(struct client *k);
/** Ends the card if it's ours, and says whether all was well: what main() returns. */
int client_end(struct client *k);
/** How the card's process ended: its exit code, or 128 + the signal; -1: it still runs. */
int client_card_ended(struct client *k);

/** PCI's command register (memory, bus master) and the MSI, switched on. */
void client_enable(struct client *k);

/** BAR 0. */
u32 rd32(struct client *k, u32 at);
void wr32(struct client *k, u32 at, u32 v);
/** An entry of the GGTT's table, at BAR 0 + 8 MiB + 8 * page. */
u64 rd64(struct client *k, u32 at);
void wr64(struct client *k, u32 at, u64 v);
/** Until its bits under mask are v; false: not within ms. */
bool wait32(struct client *k, u32 at, u32 mask, u32 v, int ms);
u32 cfg32(struct client *k, u32 at);
void cfg_write(struct client *k, u32 at, u32 v, u32 bytes);
/** Whether there was an MSI since the last time this was asked, waiting for one so long. */
bool client_msi(struct client *k, int ms);

/** More of the machine's memory, at that address. client_unshare gives the error's number, 0: none. */
u8 *client_share(struct client *k, u64 address, u64 size, bool writable);
int client_unshare(struct client *k, u64 address, u64 size);
/** The whole card, as QEMU does it when the machine is reset. */
void client_reset(struct client *k);

/** What was said by the card so far has these words. */
bool client_said(struct client *k, const char *words);

/** Counts what isn't so, and says it. */
void check_at(const char *file, int line, bool ok, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
#define check(ok, ...) check_at(__FILE__, __LINE__, ok, __VA_ARGS__)
extern int checks_failed;

// ------------------------------------------------- messages, one at a time

/** Sends one message, with file descriptors; false: nobody's there. */
bool client_send(struct client *k, u16 command, u32 flags, const void *data, u32 n, const int *fds, int nfds);
/**
 * Its answer: how many bytes came besides the header, at most `most` of which are put in `to`; -errno: an error;
 * -10000: no answer, or nobody there. fd: one that came along, or -1 (NULL: closed).
 */
int client_reply(struct client *k, void *to, u32 most, int *fd);
/** Both. */
int client_ask(struct client *k, u16 command, const void *data, u32 n, void *to, u32 most);
