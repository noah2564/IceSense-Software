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

    // Flat line icons (24x24, stroke = text colour): the button shows the theme it switches to.
    const ICONS = {
        sun: ['circle:12,12,4', 'M12 2v2', 'M12 20v2', 'M4.93 4.93l1.41 1.41', 'M17.66 17.66l1.41 1.41',
              'M2 12h2', 'M20 12h2', 'M4.93 19.07l1.41-1.41', 'M17.66 6.34l1.41-1.41'],
        moon: ['M21 12.79A9 9 0 1 1 11.21 3 7 7 0 0 0 21 12.79z'],
    };
    const NS = 'http://www.w3.org/2000/svg';
    const icon = (name) => {
        const svg = document.createElementNS(NS, 'svg');
        const attrs = { viewBox: '0 0 24 24', fill: 'none', stroke: 'currentColor', 'stroke-width': '2',
                        'stroke-linecap': 'round', 'stroke-linejoin': 'round', 'aria-hidden': 'true' };
        for (const k in attrs) svg.setAttribute(k, attrs[k]);
        for (const part of ICONS[name]) {
            let el;
            if (part.startsWith('circle:')) {
                const [cx, cy, r] = part.slice(7).split(',');
                el = document.createElementNS(NS, 'circle');
                el.setAttribute('cx', cx); el.setAttribute('cy', cy); el.setAttribute('r', r);
            } else {
                el = document.createElementNS(NS, 'path');
                el.setAttribute('d', part);
            }
            svg.append(el);
        }
        return svg;
    };

    const paint = () => {
        document.querySelectorAll('.theme-toggle').forEach(btn => {
            const dark = effective() === 'dark';
            btn.replaceChildren(icon(dark ? 'sun' : 'moon'));
            btn.title = dark ? 'Switch to light theme' : 'Switch to dark theme';
            btn.setAttribute('aria-label', btn.title);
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
