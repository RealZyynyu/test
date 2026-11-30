# Desktop UI smoke test

The Playwright smoke test launches the static desktop in Chromium, captures the Welcome screen and each app window, and checks theme switching, Terminal preview commands, Finder navigation and browser-console errors.

Run from the repository root:

```sh
npm install --no-save playwright
npx playwright install chromium
node ui/desktop/tests/smoke.mjs
```

Screenshots are written to `artifacts/vulpes-ui/`. The test uses an isolated browser and does not connect to the host filesystem or execute OS commands from the UI.
