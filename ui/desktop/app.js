(() => {
  const root = document.documentElement;
  const windows = [...document.querySelectorAll('.window')];
  const dockApps = [...document.querySelectorAll('.dock-app')];
  let zIndex = 5;
  let activeApp = 'welcome';

  function activate(app) {
    activeApp = app;
    windows.forEach((win) => {
      const shown = win.dataset.app === app;
      win.hidden = !shown;
      win.classList.toggle('active', shown);
      if (shown) win.style.zIndex = String(++zIndex);
    });
    dockApps.forEach((button) => {
      button.classList.toggle('active', button.dataset.open === app);
    });
  }

  document.querySelectorAll('[data-open]').forEach((button) => {
    button.addEventListener('click', () => activate(button.dataset.open));
  });

  windows.forEach((win) => {
    win.addEventListener('pointerdown', () => {
      windows.forEach((item) => item.classList.toggle('active', item === win));
      win.style.zIndex = String(++zIndex);
      activeApp = win.dataset.app;
      dockApps.forEach((button) => button.classList.toggle('active', button.dataset.open === activeApp));
    });
    const [close, minimize, fullscreen] = win.querySelectorAll('.traffic .light');
    close.addEventListener('click', () => {
      win.hidden = true;
      if (activeApp === win.dataset.app) activate('finder');
    });
    minimize.addEventListener('click', () => { win.hidden = true; });
    fullscreen.addEventListener('click', () => win.classList.toggle('fullscreen'));
  });

  document.querySelectorAll('[data-theme-choice]').forEach((button) => {
    button.addEventListener('click', () => {
      root.dataset.theme = button.dataset.themeChoice;
      document.querySelectorAll('[data-theme-choice]').forEach((item) => item.classList.toggle('selected', item === button));
    });
  });

  document.getElementById('reduce-transparency').addEventListener('change', (event) => {
    root.dataset.reducedTransparency = String(event.target.checked);
  });

  document.querySelectorAll('[data-folder]').forEach((button) => {
    button.addEventListener('click', () => {
      document.querySelectorAll('[data-folder]').forEach((item) => item.classList.toggle('selected', item === button));
      document.getElementById('folder-name').textContent = button.dataset.folder;
      const grid = document.getElementById('file-grid');
      const names = button.dataset.folder === 'Applications'
        ? ['Finder', 'Notes', 'Arcade', 'Settings', 'About', 'Credits', 'Terminal']
        : button.dataset.folder === 'Downloads' ? ['No downloads yet'] : ['Applications', 'Getting Started', 'Documents', 'Downloads'];
      grid.replaceChildren(...names.map((name) => {
        const item = document.createElement('button');
        item.className = 'file-item';
        item.innerHTML = '<span class="file-icon ' + (name === 'Getting Started' ? 'doc' : 'folder') + '">' + (name === 'Getting Started' ? '▤' : '▰') + '</span><span></span>';
        item.lastElementChild.textContent = name;
        if (['Finder','Notes','Arcade','Settings','About','Credits','Terminal'].includes(name)) item.addEventListener('dblclick', () => activate(name.toLowerCase()));
        return item;
      }));
    });
  });

  document.querySelectorAll('.note-choice').forEach((button) => {
    button.addEventListener('click', () => {
      document.querySelectorAll('.note-choice').forEach((item) => item.classList.toggle('selected', item === button));
      document.getElementById('note-title').value = button.textContent;
      document.getElementById('note-body').value = button.textContent === 'Desktop ideas'
        ? 'Window system\nDock polish\nA small, focused desktop.'
        : 'A desktop built from the ground up.\n\nThis is your space. Make it yours.\n\n— VULPES OS';
    });
  });
  document.getElementById('new-note').addEventListener('click', () => {
    document.getElementById('note-title').value = 'New Note';
    document.getElementById('note-body').value = '';
    document.getElementById('note-title').focus();
  });

  const terminal = document.getElementById('terminal-content');
  const terminalForm = document.getElementById('terminal-form');
  terminalForm.addEventListener('submit', (event) => {
    event.preventDefault();
    const input = document.getElementById('terminal-input');
    const command = input.value.trim();
    const line = document.createElement('p');
    line.textContent = 'vulpes ~ % ' + command;
    terminal.insertBefore(line, terminalForm);
    const output = document.createElement('p');
    if (command === 'help') output.textContent = 'Preview commands: help, date, clear, about';
    else if (command === 'date') output.textContent = new Date().toString();
    else if (command === 'about') output.textContent = 'VULPES OS desktop UI preview — isolated browser prototype.';
    else if (command === 'clear') {
      [...terminal.querySelectorAll('p')].forEach((p) => p.remove());
      input.value = '';
      return;
    } else if (command) output.textContent = 'Command not found in preview: ' + command;
    terminal.insertBefore(output, terminalForm);
    input.value = '';
    terminal.scrollTop = terminal.scrollHeight;
  });

  function updateClock() {
    const now = new Date();
    document.getElementById('clock').textContent = now.toLocaleDateString(undefined, { weekday: 'short' }) + ' ' + now.toLocaleTimeString(undefined, { hour: 'numeric', minute: '2-digit' });
  }
  updateClock();
  setInterval(updateClock, 30000);

  activate('welcome');
})();