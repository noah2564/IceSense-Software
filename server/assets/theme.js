/* Light/dark theme switcher.
 * Load this in <head> (no defer) so the stored theme applies before first
 * paint. Buttons with class="theme-toggle" flip the theme; the choice is
 * saved per browser in localStorage. Until the user picks one, the system
 * preference decides. */
(() => {
    'use strict';

    const KEY = 'auth-theme';
    const root = document.documentElement;
    const media = matchMedia('(prefers-color-scheme: dark)');

    const stored = localStorage.getItem(KEY);
    if (stored === 'light' || stored === 'dark') root.dataset.theme = stored;

    const effective = () => root.dataset.theme || (media.matches ? 'dark' : 'light');

    const paint = () => {
        document.querySelectorAll('.theme-toggle').forEach(btn => {
            const dark = effective() === 'dark';
            btn.textContent = dark ? '☀️' : '🌙';
            btn.title = dark ? 'Switch to light theme' : 'Switch to dark theme';
        });
    };

    document.addEventListener('DOMContentLoaded', () => {
        paint();
        document.addEventListener('click', (e) => {
            const btn = e.target.closest('.theme-toggle');
            if (!btn) return;
            const next = effective() === 'dark' ? 'light' : 'dark';
            root.dataset.theme = next;
            localStorage.setItem(KEY, next);
            paint();
        });
    });

    // Follow live system changes while the user hasn't picked a theme.
    media.addEventListener('change', paint);
})();
