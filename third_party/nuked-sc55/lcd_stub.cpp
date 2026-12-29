/* OS Adapter: upstream's lcd.cpp is an SDL window with the module's panel.  No panel here. */
#include "lcd.h"
int lcd_width = 0, lcd_height = 0;
uint32_t lcd_col1 = 0, lcd_col2 = 0;
void LCD_SetBackPath(const std::string &) {}
void LCD_Init(void) {}
void LCD_UnInit(void) {}
void LCD_Write(uint32_t, uint8_t) {}
void LCD_Enable(uint32_t) {}
bool LCD_QuitRequested() { return false; }
void LCD_Sync(void) {}
void LCD_Update(void) {}
