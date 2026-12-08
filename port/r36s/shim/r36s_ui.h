/* Dragon Net Battle's drawing (r36s_ui.c) */
#ifndef R36S_UI_H
#define R36S_UI_H
#include <stdint.h>
#define UI_W 640
#define UI_H 480
#define UI_RGB(r, g, b) (0xFF000000u | (uint32_t)(b) << 16 | (uint32_t)(g) << 8 | (uint32_t)(r))
#define UI_WHITE UI_RGB(255, 255, 255)
#define UI_CYAN UI_RGB(40, 200, 240)
#define UI_ORANGE UI_RGB(255, 140, 20)
#define UI_YELLOW UI_RGB(255, 222, 70)
#define UI_GREY UI_RGB(160, 178, 205)
#define UI_GREEN UI_RGB(90, 230, 110)
#define UI_RED UI_RGB(255, 90, 80)
enum { UI_FONT_TITLE, UI_FONT_BOLD, UI_FONT_ITALIC };
enum { UI_LEFT, UI_CENTER, UI_RIGHT };
extern uint32_t gUiPx[UI_W * UI_H];
void Ui_Init(void);
void Ui_Target(uint32_t *px);
void Ui_Screen(const char *sub);
void Ui_Fill(int x, int y, int w, int h, uint32_t c, int alpha);
void Ui_Plate(int x, int y, int w, int h, int skew, uint32_t top, uint32_t bottom, uint32_t border, int bw, int alpha);
void Ui_Circle(int cx, int cy, int r, uint32_t c, int alpha);
int Ui_TextW(int font, int px, const char *s);
void Ui_Text(int font, int px, int x, int y, const char *s, int align, uint32_t top, uint32_t bottom, uint32_t olc, int ol, int shadow);
int Ui_Button(int x, char key, const char *what);
void Ui_Buttons(char k1, const char *w1, char k2, const char *w2, char k3, const char *w3);
void Ui_Item(int x, int y, int w, int h, const char *text, int chosen, int size);
void Ui_ItemTint(int x, int y, int w, int h, const char *text, int chosen, int size, uint32_t tint);
void Ui_Panel(int x, int y, int w, int h);
void Ui_Signal(int x, int y, uint32_t c);
#endif
