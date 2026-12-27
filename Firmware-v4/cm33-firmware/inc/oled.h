#ifndef OLED_H
#define OLED_H

void init_oled();
int oled_enable(int en);
int oled_scr_enable(unsigned int scr_id, bool enable);
int oled_brightness(unsigned int bval);

#endif
