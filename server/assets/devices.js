/* Devices page: rename, release token, delete (api/devices.php, CSRF). */
(() => {
    'use strict';

    const csrf = document.querySelector('meta[name="csrf"]').content;
    const msg = document.getElementById('msg');
    const say = (text, bad) => {
        msg.textContent = text;
        msg.className = 'msg ' + (bad ? 'error' : 'ok');
        msg.hidden = false;
    };

    async function post(fields) {
        const body = new FormData();
        Object.entries(fields).forEach(([k, v]) => body.set(k, v));
        body.set('csrf', csrf);
        const res = await fetch('api/devices.php', { method: 'POST', body });
        const j = await res.json().catch(() => ({ ok: false, error: 'HTTP ' + res.status }));
        if (!j.ok) throw new Error(j.error || 'HTTP ' + res.status);
        return j;
    }

    // Times in the browser's zone.
    document.querySelectorAll('time[data-ts]').forEach((t) => {
        t.textContent = new Date(+t.dataset.ts).toLocaleString(undefined, { dateStyle: 'medium', timeStyle: 'short' });
    });

    document.querySelectorAll('tr[data-device]').forEach((tr) => {
        const device = tr.dataset.device;

        tr.querySelector('form[data-action="rename"]').addEventListener('submit', async (e) => {
            e.preventDefault();
            const label = e.target.label.value.trim();
            try {
                await post({ action: 'rename', device, label });
                location.reload();
            } catch (err) { say(err.message, true); }
        });

        const release = tr.querySelector('[data-action="release"]');
        if (release) release.addEventListener('click', async () => {
            if (!confirm('Release ' + device + '?\n\nThe next API token that uploads for this board becomes its owner. '
                + 'Do this when the board got a new token.')) return;
            try {
                await post({ action: 'release', device });
                location.reload();
            } catch (err) { say(err.message, true); }
        });

        tr.querySelector('[data-action="delete"]').addEventListener('click', async () => {
            const typed = prompt('Delete ' + device + ' and ALL its readings and raw captures? This cannot be undone.\n\n'
                + 'Type the device id to confirm:');
            if (typed === null) return;
            try {
                const j = await post({ action: 'delete', device, confirm: typed.trim() });
                say(device + ' deleted (' + j.deleted.toLocaleString() + ' readings).');
                tr.remove();
            } catch (err) { say(err.message, true); }
        });
    });
})();
