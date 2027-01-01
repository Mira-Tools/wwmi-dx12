#pragma once
// What camera_input.cpp does at every present of ReShade, without ReShade and Windows, for the test.
#include <bitset>
#include <cstdint>

namespace MiraDx12 {

class InputTaker {
public:
    struct Cursor {
        int x = 0, y = 0; // in the window
        int wheel = 0; // notches since the last present, away from the user
    };
    // The window of the game and what ReShade knows of its input.
    struct Window {
        virtual bool Down(uint32_t key) = 0; // by the system, past nothing
        virtual bool Heard(uint32_t key) = 0; // by the messages ReShade saw, kept from the game or not
        virtual Cursor Look() = 0;
        virtual void Size(int& width, int& height) = 0;
        virtual void LetGo(uint32_t key) = 0; // tells the game that it came up
        virtual void Center() = 0; // the cursor, if the game hides it
        virtual void Keep() = 0; // the input of the next frame from the game

    protected:
        ~Window() = default;
    };
    struct Motion {
        float right = 0, down = 0, wheel = 0; // as Mira/Camera.h AddMouse takes them
    };

    // At every present while the camera flies and the game has the keyboard, and Stop when that is over.
    Motion Present(Window& w, double seconds);
    void Stop();
    bool Keeps() const { return state_ == State::Keeping; }
    // While it keeps the input, ReShade tells everybody that no key is down.
    const std::bitset<256>& Keys() const { return keys_; }
    // A key is down for both the system and ReShade, which should not be: the input is not kept.
    bool Leaks() const { return leaks_; }

private:
    enum class State : uint8_t { Idle, LettingGo, Keeping };
    State state_ = State::Idle;
    int wait_ = 0;
    std::bitset<256> keys_;
    bool leaks_ = false;
    bool looked_ = false;
    Cursor last_;
    bool edge_x_ = false, edge_y_ = false; // it was moved into the edge, rather than lying there
};

} // namespace MiraDx12
