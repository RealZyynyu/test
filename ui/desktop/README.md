# VULPES OS desktop UI preview

A self-contained browser prototype for the VULPES OS desktop layer. This is a presentation and interaction prototype, not a native compositor and not a port of macOS. It does not depend on Windows, Linux desktop environments, or macOS internals.

## Run

Open `index.html` in a modern browser, or serve this directory with any static file server. No build step or package install is required.

## Included

- Desktop wallpaper and menu bar
- Window frames with traffic-light controls, focus stacking, minimize/close and full-screen styling
- Translucent Dock with active app indicators
- Finder-style file navigation, Notes, Arcade, Settings, About, Terminal and Welcome
- Light/dark appearance and reduced-transparency setting
- Responsive layout and reduced-motion support

The Terminal and file browser are intentionally simulated. They do not execute host commands or access the host filesystem. This prototype is designed to be adapted to a future VULPES compositor or shell API.

## Structure

- `index.html` — desktop markup and app surfaces
- `styles.css` — tokens, window chrome, Dock, sidebars and themes
- `app.js` — window manager interactions and demo app behavior
