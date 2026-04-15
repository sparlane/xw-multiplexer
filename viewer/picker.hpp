#pragma once
#include <stdint.h>

struct ViewerDisplayImpl;
struct ViewerConnection;
struct Picker;

Picker *picker_create(ViewerDisplayImpl *impl);
void    picker_destroy(Picker *p);
void    picker_refresh(Picker *p);
void    picker_run(Picker *p, ViewerConnection *conn);
