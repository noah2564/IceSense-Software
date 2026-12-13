/* Admin panel: posts row buttons, role dropdowns and forms to api/admin.php */
(() => {
    'use strict';

    const csrf = document.querySelector('meta[name="csrf"]').content;

    const post = async (data) => {
        const body = new FormData();
        for (const [k, v] of Object.entries(data)) body.set(k, v);
        body.set('csrf', csrf);
        const res = await fetch('api/admin.php', { method: 'POST', body });
        return res.json();
    };

    /* Shows a freshly created or rotated kiosk token once. The table around it
       stays stale on purpose: reloading now would take the token off screen. */
    const revealToken = (res) => {
        const box = document.getElementById('token-reveal');
        box.hidden = false;
        const title = box.querySelector('#token-reveal-title');
        if (title && res.token_title) title.textContent = res.token_title;
        box.querySelector('#new-token').textContent = res.token;
        const urlEl  = box.querySelector('.token-url');
        const urlBox = document.getElementById('token-url-box');
        if (urlEl)  urlEl.textContent = res.login_url || '';
        if (urlBox) urlBox.hidden = !res.login_url;
        // API tokens get a curl command that tests them instead of a login URL.
        const apiEl  = document.getElementById('new-token-api');
        const apiBox = document.getElementById('token-api-box');
        if (apiEl)  apiEl.textContent = res.api_example || '';
        if (apiBox) apiBox.hidden = !res.api_example;
        box.scrollIntoView({ behavior: 'smooth', block: 'center' });
    };

    /* ---- row action buttons ---- */

    document.addEventListener('click', async (e) => {
        const btn = e.target.closest('button[data-action]');
        if (!btn) return;

        const data = { ...btn.dataset };
        if (data.confirm && !window.confirm(data.confirm)) return;
        delete data.confirm;

        btn.disabled = true;
        try {
            const res = await post(data);
            if (res.ok) {
                // Rotation hands back a new token — show it instead of reloading.
                if (res.token) { revealToken(res); btn.disabled = false; return; }
                if (res.notice) alert(res.notice);
                location.reload();
                return;
            }
            alert(res.error || 'Action failed.');
        } catch {
            alert('Network error — try again.');
        }
        btn.disabled = false;
    });

    /* ---- role dropdowns ---- */

    document.querySelectorAll('select.role-select').forEach(sel => {
        sel.dataset.previous = sel.value;
        sel.addEventListener('change', async () => {
            sel.disabled = true;
            try {
                const res = await post({ action: sel.dataset.action, id: sel.dataset.id, role: sel.value });
                if (res.ok) { location.reload(); return; }
                alert(res.error || 'Could not change the role.');
            } catch {
                alert('Network error — try again.');
            }
            sel.value = sel.dataset.previous;   // put it back on failure
            sel.disabled = false;
        });
    });

    /* ---- set-password dialog ---- */

    const dialog = document.getElementById('password-dialog');
    const pwError = document.getElementById('pw-error');
    const pwNew = document.getElementById('pw-new');
    const pwNew2 = document.getElementById('pw-new2');
    let pwUserId = null;

    document.addEventListener('click', (e) => {
        const btn = e.target.closest('button[data-password-for]');
        if (!btn) return;
        pwUserId = btn.dataset.passwordFor;
        document.getElementById('pw-username').textContent = btn.dataset.username;
        pwNew.value = pwNew2.value = '';
        pwError.hidden = true;
        dialog.showModal();
        pwNew.focus();
    });

    document.getElementById('pw-save')?.addEventListener('click', async () => {
        const fail = (text) => { pwError.textContent = text; pwError.hidden = false; };
        if (pwNew.value.length < 8) return fail('Password must be at least 8 characters.');
        if (pwNew.value !== pwNew2.value) return fail('The passwords do not match.');

        try {
            const res = await post({ action: 'user_set_password', id: pwUserId, password: pwNew.value });
            if (res.ok) { dialog.close(); location.reload(); return; }
            fail(res.error || 'Could not set the password.');
        } catch {
            fail('Network error — try again.');
        }
    });

    /* ---- per-user groups dialog ---- */

    const gDialog = document.getElementById('groups-dialog');
    const gError = document.getElementById('gr-error');
    const gBoxes = () => [...document.querySelectorAll('#gr-list input[type=checkbox]')];
    let gUserId = null;

    document.addEventListener('click', (e) => {
        const btn = e.target.closest('button[data-groups-for]');
        if (!btn || !gDialog) return;
        gUserId = btn.dataset.groupsFor;
        document.getElementById('gr-username').textContent = btn.dataset.username;
        const current = (btn.dataset.groupIds || '').split(',').filter(Boolean);
        gBoxes().forEach(box => { box.checked = current.includes(box.value); });
        gError.hidden = true;
        gDialog.showModal();
    });

    document.getElementById('gr-save')?.addEventListener('click', async () => {
        const ids = gBoxes().filter(b => b.checked).map(b => b.value).join(',');
        try {
            const res = await post({ action: 'user_set_groups', id: gUserId, group_ids: ids });
            if (res.ok) { gDialog.close(); location.reload(); return; }
            gError.textContent = res.error || 'Could not save the groups.';
            gError.hidden = false;
        } catch {
            gError.textContent = 'Network error — try again.';
            gError.hidden = false;
        }
    });

    /* ---- email dialog (admin sets someone else's address) ---- */

    const emDialog = document.getElementById('email-dialog');
    const emError = document.getElementById('em-error');
    const emAddress = document.getElementById('em-address');
    const emWelcome = document.getElementById('em-welcome');
    let emUserId = null;

    document.addEventListener('click', (e) => {
        const btn = e.target.closest('button[data-email-for]');
        if (!btn) return;
        emUserId = btn.dataset.emailFor;
        document.getElementById('em-username').textContent = btn.dataset.username;
        emAddress.value = btn.dataset.email || '';
        if (emWelcome) emWelcome.checked = false;
        emError.hidden = true;
        emDialog.showModal();
        emAddress.focus();
    });

    document.getElementById('em-save')?.addEventListener('click', async () => {
        const fail = (text) => { emError.textContent = text; emError.hidden = false; };
        const address = emAddress.value.trim();
        if (emWelcome?.checked && address === '') return fail('There is no address to send a welcome to.');

        try {
            const res = await post({
                action: 'user_set_email',
                id: emUserId,
                email: address,
                send_welcome: emWelcome?.checked ? '1' : '0',
            });
            if (res.ok) {
                emDialog.close();
                if (res.notice) alert(res.notice);
                location.reload();
                return;
            }
            fail(res.error || 'Could not save the address.');
        } catch {
            fail('Network error — try again.');
        }
    });

    /* ---- panel forms: user_create / group_create / group_update / token_create ---- */

    document.addEventListener('submit', async (e) => {
        const form = e.target.closest('form.js-admin');
        if (!form) return;
        e.preventDefault();

        const btn = form.querySelector('button[type=submit]');
        btn.disabled = true;

        const body = new FormData(form);
        body.set('csrf', csrf);
        try {
            const res = await (await fetch('api/admin.php', { method: 'POST', body })).json();
            if (!res.ok) {
                alert(res.error || 'Action failed.');
                btn.disabled = false;
                return;
            }
            if (res.token) {
                // New kiosk token: show it once instead of reloading right away.
                revealToken(res);
                form.reset();
                btn.disabled = false;
            } else {
                if (res.notice) alert(res.notice);   // e.g. "the welcome email could not be sent"
                location.reload();
            }
        } catch {
            alert('Network error — try again.');
            btn.disabled = false;
        }
    });

    /* ---- copy buttons in the token reveal box (token / kiosk URL) ---- */

    // navigator.clipboard only exists on https (or localhost), and admin panels
    // often run over plain http on a LAN — fall back to a throwaway textarea.
    async function copyText(text) {
        try {
            if (navigator.clipboard) { await navigator.clipboard.writeText(text); return true; }
        } catch { /* fall through */ }
        const ta = document.createElement('textarea');
        ta.value = text;
        ta.setAttribute('readonly', '');
        ta.style.position = 'fixed';
        ta.style.opacity = '0';
        document.body.appendChild(ta);
        ta.select();
        let ok = false;
        try { ok = document.execCommand('copy'); } catch { ok = false; }
        ta.remove();
        return ok;
    }

    document.addEventListener('click', async (e) => {
        const btn = e.target.closest('[data-copy]');
        if (!btn) return;
        const src  = document.querySelector(btn.dataset.copy);
        const text = src?.textContent.trim() || '';
        if (!text) return;
        const ok  = await copyText(text);
        const old = btn.textContent;
        btn.textContent = ok ? 'Copied!' : 'Press Ctrl+C';
        if (!ok) {                       // let the user copy it by hand
            const range = document.createRange();
            range.selectNodeContents(src);
            const sel = getSelection();
            sel.removeAllRanges();
            sel.addRange(range);
        }
        setTimeout(() => { btn.textContent = old; }, 1500);
    });
})();
