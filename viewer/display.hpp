#pragma once

class ViewerConnection;

struct ViewerDisplayImpl; // defined in display.cpp

class ViewerDisplay
{
  public:
    ViewerDisplay();
    ~ViewerDisplay();

    bool init();
    void run(ViewerConnection &conn);

    ViewerDisplayImpl *impl_;
};
