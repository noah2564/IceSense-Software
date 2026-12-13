/* Account page: posts the two forms to api/account.php */
(() => {
    'use strict';

    const csrf = document.querySelector('meta[name="csrf"]').content;
    const msg = document.getElementById('msg');

    const show = (text, ok) => {
        msg.textContent = text;
        msg.className = 'msg ' + (ok ? 'ok' : 'error');
        msg.hidden = false;
        msg.scrollIntoView({ behavior: 'smooth', block: 'nearest' });
    };

    const post = async (data) => {
        const body = new FormData();
        for (const [k, v] of Object.entries(data)) body.set(k, v);
        body.set('csrf', csrf);
        return (await fetch('api/account.php', { method: 'POST', body })).json();
    };

    /* Plain buttons: turn 2FA on, forget devices, cancel an address change. */
    document.addEventListener('click', async (e) => {
        const btn = e.target.closest('[data-account-action]');
        if (!btn) return;
        e.preventDefault();
        if (btn.dataset.confirm && !window.confirm(btn.dataset.confirm)) return;

        btn.disabled = true;
        try {
            const res = await post({ action: btn.dataset.accountAction });
            show(res.ok ? (res.message || 'Saved.') : (res.error || 'Something went wrong.'), res.ok);
            if (res.ok && res.reload) setTimeout(() => location.reload(), 600);
        } catch {
            show('Network error — try again.', false);
        }
        btn.disabled = false;
    });

    document.querySelectorAll('form.js-account').forEach(form => {
        form.addEventListener('submit', async (e) => {
            e.preventDefault();
            const btn = form.querySelector('button[type=submit]');
            btn.disabled = true;

            const body = new FormData(form);
            body.set('action', form.dataset.action);
            body.set('csrf', csrf);

            try {
                const res = await (await fetch('api/account.php', { method: 'POST', body })).json();
                if (res.ok) {
                    show(res.message || 'Saved.', true);
                    form.querySelectorAll('input[type=password], input[name=code]')
                        .forEach(i => { i.value = ''; });
                    if (res.reload) setTimeout(() => location.reload(), 600);
                } else {
                    show(res.error || 'Something went wrong.', false);
                }
            } catch {
                show('Network error — try again.', false);
            }
            btn.disabled = false;
        });
    });
})();
