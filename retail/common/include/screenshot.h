#ifndef SCREENSHOT_H
#define SCREENSHOT_H

// screenshots.tar on DSi/3DS: 50 BMPs of 256x384, both screens in each.
// The file is created empty, and each entry (tar header + BMP) is written
// when the screenshot is taken.
#define SCREENSHOT_TAR_HEADER_SIZE 0x200
#define SCREENSHOT_BMP_SIZE        0x30046
#define SCREENSHOT_WRITE_SIZE      (SCREENSHOT_TAR_HEADER_SIZE + SCREENSHOT_BMP_SIZE)
#define SCREENSHOT_ENTRY           0x30400 // Entry size, padded to 512 bytes
#define SCREENSHOT_TAR_SIZE        (50 * SCREENSHOT_ENTRY + 0x400) // Entries and end of archive

#endif // SCREENSHOT_H
