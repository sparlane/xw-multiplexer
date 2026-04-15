#pragma once
#include <stdint.h>

struct ViewerDisplayImpl;
struct Picker;

Picker *picker_create(ViewerDisplayImpl *impl);
void    picker_destroy(Picker *p);
void    picker_refresh(Picker *p);
void    picker_handle_click(Picker *p, int32_t x, int32_t y);
