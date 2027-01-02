#pragma once

// The process that copies and encodes one viewer's screen, which the host
// starts for it (see ScreenProcess).

// tailview screen: that process. Only a host can run it.
int runScreen();
