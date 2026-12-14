#ifndef SCREENSHOT_H
#define SCREENSHOT_H

// screenshots.tar on DSi/3DS has room for 100 slots. A screenshot of one screen is a
// 256x192 BMP and takes one slot, a screenshot of both screens is a single 256x384 BMP
// and takes two slots. Entries (tar header + BMP) follow each other without gaps, so
// the file is a valid tar archive however they are mixed.
// The file is created empty, and each entry is written when the screenshot is taken.
#define SCREENSHOT_SLOTS           100
#define SCREENSHOT_TAR_HEADER_SIZE 0x200
#define SCREENSHOT_BMP_SIZE_ONE    0x18046 // 256x192 RGB565 and the BMP header
#define SCREENSHOT_BMP_SIZE_BOTH   0x30046 // 256x384
#define SCREENSHOT_SLOT            0x18400 // Entry of one screen, padded to 512 bytes
#define SCREENSHOT_BOTH            0x30400 // Entry of both screens, 0x400 less than two slots
#define SCREENSHOT_TAR_SIZE        (SCREENSHOT_SLOTS * SCREENSHOT_SLOT + 0x400) // Entries and end of archive

// For a screenshot that takes 1 or 2 slots
#define SCREENSHOT_BMP_SIZE(slots)   ((slots) == 2 ? SCREENSHOT_BMP_SIZE_BOTH : SCREENSHOT_BMP_SIZE_ONE)
#define SCREENSHOT_WRITE_SIZE(slots) (SCREENSHOT_TAR_HEADER_SIZE + SCREENSHOT_BMP_SIZE(slots))

// Where the next entry goes: slots used and how many of the entries were of both screens
#define SCREENSHOT_OFFSET(slotsUsed, bothUsed) ((slotsUsed) * SCREENSHOT_SLOT - (bothUsed) * (2 * SCREENSHOT_SLOT - SCREENSHOT_BOTH))

#endif // SCREENSHOT_H
