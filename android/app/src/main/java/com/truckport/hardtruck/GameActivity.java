package com.truckport.hardtruck;

import org.libsdl.app.SDLActivity;

/** Runs the recompiled game (libmain.so) through SDL2. */
public class GameActivity extends SDLActivity {
    @Override
    protected String[] getLibraries() {
        return new String[] { "SDL2", "main" };
    }
}
