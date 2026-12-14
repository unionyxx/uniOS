/* uniOS shared theme control. Loaded by the landing page and concatenated
   into wiki.js by tools/docs_site.py. The pre-paint snippet in each page's
   <head> applies the stored theme before first paint; this wires the UI. */
(function () {
    'use strict';

    var root = document.documentElement;
    var media = window.matchMedia ? window.matchMedia('(prefers-color-scheme: dark)') : null;

    function stored() {
        try { return localStorage.getItem('theme'); } catch (e) { return null; }
    }

    function apply(theme) {
        root.setAttribute('data-theme', theme);
        var buttons = document.querySelectorAll('[data-theme-btn]');
        for (var i = 0; i < buttons.length; i++) {
            var on = buttons[i].getAttribute('data-theme-btn') === theme;
            buttons[i].classList.toggle('active', on);
            buttons[i].setAttribute('aria-pressed', on ? 'true' : 'false');
        }
        var meta = document.querySelector('meta[name="theme-color"]');
        if (meta) meta.setAttribute('content', theme === 'dark' ? '#000000' : '#ffffff');
    }

    function setTheme(theme) {
        apply(theme);
        try { localStorage.setItem('theme', theme); } catch (e) {}
    }

    var buttons = document.querySelectorAll('[data-theme-btn]');
    for (var i = 0; i < buttons.length; i++) {
        buttons[i].addEventListener('click', function () {
            setTheme(this.getAttribute('data-theme-btn'));
        });
    }

    var saved = stored();
    apply(saved === 'light' || saved === 'dark' ? saved : (media && media.matches ? 'dark' : 'light'));

    /* Follow the OS theme live until the visitor picks a side explicitly. */
    if (media && media.addEventListener) {
        media.addEventListener('change', function (e) {
            var s = stored();
            if (s !== 'light' && s !== 'dark') apply(e.matches ? 'dark' : 'light');
        });
    }
})();
