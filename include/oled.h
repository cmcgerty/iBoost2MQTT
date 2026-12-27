#pragma once

// Start the OLED task (core 0). Safe to call when no display is fitted:
// it logs a warning and the rest of the firmware carries on.
void oled_start(void);
