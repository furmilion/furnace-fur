/* Headless no-op LCD for sc55mon: mcu.cpp drives the LCD controller
 * (LCD_Write/LCD_Enable) but the harness has no display. */
#include "lcd.h"

int lcd_width = 320;
int lcd_height = 80;
uint32_t lcd_col1 = 0x000000;
uint32_t lcd_col2 = 0x78b500;

void LCD_SetBackPath(const std::string &path) { (void)path; }
void LCD_Init(void) {}
void LCD_UnInit(void) {}
void LCD_Write(uint32_t address, uint8_t data) { (void)address; (void)data; }
void LCD_Enable(uint32_t enable) { (void)enable; }
bool LCD_QuitRequested() { return false; }
void LCD_Sync(void) {}
void LCD_Update(void) {}
