/* Raw captures page: local times, delete a session (admins, api/raw_sessions.php, CSRF). */
(() => {
    'use strict';

    const csrf = document.querySelector('meta[name="csrf"]').content;
    const msg = document.getElementById('msg');
    const say = (text, bad) => {
        msg.textContent = text;
        msg.className = 'msg ' + (bad ? 'error' : 'ok');
        msg.hidden = false;
    };

    document.querySelectorAll('time[data-ts]').forEach((t) => {
        t.textContent = new Date(+t.dataset.ts).toLocaleString(undefined, { dateStyle: 'medium', timeStyle: 'short' });
    });

    document.querySelectorAll('tr[data-session] [data-action="delete"]').forEach((btn) => {
        const tr = btn.closest('tr');
        const { device, session } = tr.dataset;
        btn.addEventListener('click', async () => {
            if (!confirm('Delete raw capture ' + session + ' of ' + device + '? This cannot be undone.\n\n'
                + 'A board that still has blocks of it would upload them again.')) return;
            const body = new FormData();
            body.set('action', 'delete');
            body.set('device', device);
            body.set('session', session);
            body.set('csrf', csrf);
            btn.disabled = true;
            try {
                const res = await fetch('api/raw_sessions.php', { method: 'POST', body });
                const j = await res.json().catch(() => ({ ok: false, error: 'HTTP ' + res.status }));
                if (!j.ok) throw new Error(j.error || 'HTTP ' + res.status);
                say('Raw capture ' + session + ' deleted (' + j.deleted_blocks.toLocaleString() + ' blocks).');
                const tbody = tr.parentElement;
                tr.remove();
                if (!tbody.children.length) tbody.closest('section').remove();
            } catch (err) {
                btn.disabled = false;
                say(err.message, true);
            }
        });
    });
})();
