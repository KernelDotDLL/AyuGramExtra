// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#pragma once

namespace Main {
class Session;
} // namespace Main

namespace Window {
class SessionController;
} // namespace Window

namespace UserLookup {

// Opens a window that resolves a username or numeric ID and shows the
// available peer data.
void Show(not_null<Window::SessionController*> controller);

} // namespace UserLookup
