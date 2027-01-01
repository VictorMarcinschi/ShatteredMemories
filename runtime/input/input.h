// PC input -> virtual Wii Remote + Nunchuk (RemoteState, runtime/input/wiimote.h).
// Sources: a pad script (SHSM_PAD_SCRIPT) and live commands (SHSM_CMD_FILE) for automated runs, keyboard +
// mouse from the window, Xbox and PlayStation controllers (input/pads.h). Headless runs use only the scripts,
// never the player's devices. Bindings: input/bindings.h; docs/CONTROLS.md.
#pragma once
#include <cstdint>

#include "input/wiimote.h"

namespace shsm {
struct CPU;
}

namespace shsm::input {

void input_init(bool devices);  // devices = false: scripts only

// Window thread (launcher/window.cpp).
void input_key(uint32_t vk, bool down);
void input_mouse_button(int button, bool down);       // 0 left, 1 right, 2 middle, 3 / 4 side
void input_mouse_pos(float x, float y, bool inside);  // 0..1 inside the game picture
void input_focus(bool focused);
// Mouse capture (SHSM_MOUSELOOK=0 off): the window hides and confines the cursor and sends raw motion, which
// moves the game's pointer. F2 releases and captures by hand; losing the focus releases.
bool input_mouselook_enabled();
void input_set_captured(bool captured, bool manual);
bool input_take_quit_request();     // window thread: the controller asked to close the game
int input_take_capture_request();  // window thread: 1 capture, -1 release, 0 none
void input_mouse_delta(int dx, int dy);
void input_mouse_wheel(int delta);  // 120 a notch, away from the player is positive

// The device the player used last (any thread): picks the overlay's page and the button pictures.
enum Device { kDeviceKeyboard = 0, kDeviceXbox = 1, kDevicePlayStation = 2, kDevices = 3 };
int last_device();

// Guest threads, once a picture while pursuers hold Harry: the ways to throw now (bit 0 back, 1 forwards, 2 left, 3 right;
// 4: the shake button, for the grabs any motion ends).
uint32_t throw_wanted();
// Guest threads, once a picture while an obstacle can be pulled down: side 1 left, 2 right. True: pull it now.
bool pull_wanted(int side);
int pull_side();  // any thread: that side while it is offered, and a moment longer; else 0
bool dial_grabbed();  // guest threads: a dial or knob is in the hand
bool phone_out();     // guest threads: the phone is in the hand
// Guest threads, once a picture: the camera behind Harry is the one in use (os/camera.cpp).
void player_view(bool on);
// Guest threads, once a picture that Harry is steered: what the right stick adds to his turning (1: to the left at full speed)
// and to the view's tilt (1: up). False: nothing.
bool player_turns(float* yaw, float* tilt);
void memento_shown();  // guest threads, once a picture while a memento is looked at: the mouse turns it

// Guest thread: the game's hints for holding things name the stick too (hint_texts.cpp).
void hint_texts(CPU& c);

// Guest thread, every poll: the main menu's line "Quit to Desktop" (main_menu.cpp).
constexpr uint32_t kMainMenuRoom = 0x80002B80;  // hint_texts.cpp uses the memory below it
void main_menu(CPU& c);
void request_quit();      // closes the game
bool quit_to_desktop();   // that was asked for in the main menu: the PC launcher ends too

// Guest thread, 100 Hz (Bluetooth tick): fills the remote's state.
void input_poll(RemoteState& st);

}  // namespace shsm::input
