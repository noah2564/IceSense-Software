/* Login page: tab switching, form submission to api/auth.php, the two-factor
 * code step, and Credential Management API integration so Chrome/Edge
 * explicitly offer to save the password and can sign the user back in on the
 * next visit. (Firefox/Safari fall back to their own save-password
 * heuristics, which this flow also satisfies: real form fields with
 * autocomplete attributes, a submit event, and a navigation after success.) */
(() => {
    'use strict';

    const csrf = document.querySelector('meta[name="csrf"]').content;
    const msg = document.getElementById('msg');
    const supportsCreds = 'credentials' in navigator && !!window.PasswordCredential;

    const twofaForm = document.getElementById('form-2fa');
    // Held from the password step so the browser can still be offered the
    // password once the code has been accepted.
    let lastCredential = null;

    const show = (text, ok = false) => {
        msg.textContent = text;
        msg.className = 'msg ' + (ok ? 'ok' : 'error');
        msg.hidden = false;
    };

    const showForm = (id) => {
        document.querySelectorAll('.auth-form').forEach(f => { f.hidden = f.id !== id; });
        msg.hidden = true;
        const shown = document.getElementById(id);
        if (shown) shown.querySelector('input:not([type=checkbox])')?.focus();
    };

    // Tabs (only rendered when both login methods are enabled)
    document.querySelectorAll('.tab').forEach(tab => {
        tab.addEventListener('click', () => {
            document.querySelectorAll('.tab').forEach(t => t.classList.toggle('active', t === tab));
            showForm(tab.dataset.target);
        });
    });

    // "Admin sign-in" link (kiosk-only mode)
    const adminLink = document.getElementById('admin-link');
    if (adminLink) {
        adminLink.addEventListener('click', (e) => {
            e.preventDefault();
            showForm('form-user');
        });
    }

    const submitLogin = async (fields) => {
        const body = new FormData();
        for (const [k, v] of Object.entries(fields)) body.set(k, v);
        body.set('csrf', csrf);
        const res = await fetch('api/auth.php', { method: 'POST', body });
        return res.json();
    };

    // Ask the browser to save/update the password (Chrome, Edge).
    const storeCredential = async () => {
        if (!supportsCreds || !lastCredential) return;
        try {
            await navigator.credentials.store(new PasswordCredential(lastCredential));
        } catch { /* insecure context or user dismissed — not a problem */ }
    };

    /* ---- second step: the emailed code ---- */

    const resendLink = document.getElementById('twofa-resend');
    let cooldownTimer = null;

    /** Keeps "Send a new code" unclickable until the server would accept it. */
    const startCooldown = (seconds) => {
        if (!resendLink) return;
        clearInterval(cooldownTimer);
        let left = Math.max(0, Number(seconds) || 0);

        const paint = () => {
            if (left <= 0) {
                clearInterval(cooldownTimer);
                resendLink.textContent = 'Send a new code';
                resendLink.classList.remove('disabled');
                return;
            }
            resendLink.textContent = `Send a new code (${left}s)`;
            resendLink.classList.add('disabled');
            left--;
        };
        paint();
        cooldownTimer = setInterval(paint, 1000);
    };

    const enterTwoFactor = (data) => {
        if (!twofaForm) return;
        document.querySelectorAll('.tabs').forEach(t => { t.hidden = true; });
        if (adminLink) adminLink.parentElement.hidden = true;
        twofaForm.querySelectorAll('.twofa-email').forEach(el => { el.textContent = data.email || ''; });
        showForm('form-2fa');
        startCooldown(data.resend_in);
        if (data.message) show(data.message, true);
    };

    resendLink?.addEventListener('click', async (e) => {
        e.preventDefault();
        if (resendLink.classList.contains('disabled')) return;
        try {
            const data = await submitLogin({ action: 'twofa_resend' });
            if (data.ok) {
                show(data.message || 'A new code is on its way.', true);
                startCooldown(data.resend_in);
            } else {
                show(data.error || 'Could not send a new code.');
            }
        } catch {
            show('Network error — try again.');
        }
    });

    document.getElementById('twofa-cancel')?.addEventListener('click', async (e) => {
        e.preventDefault();
        try { await submitLogin({ action: 'twofa_cancel' }); } catch { /* reload anyway */ }
        window.location = 'index.php';
    });

    // A code arriving by SMS/email autofill is complete on its own.
    twofaForm?.querySelector('.code-input')?.addEventListener('input', (e) => {
        const input = e.target;
        input.value = input.value.replace(/\D/g, '');
        if (input.value.length === input.maxLength) twofaForm.requestSubmit();
    });

    /* ---- form submission ---- */

    document.querySelectorAll('.js-login').forEach(form => {
        form.addEventListener('submit', async (e) => {
            e.preventDefault();
            const btn = form.querySelector('button[type=submit]');
            btn.disabled = true;
            msg.hidden = true;

            const fields = Object.fromEntries(new FormData(form));
            fields.action = form.dataset.action;

            try {
                const data = await submitLogin(fields);
                if (data.ok && data.twofa) {          // password was right, code sent
                    if (fields.action === 'user_login') {
                        lastCredential = { id: fields.username, password: fields.password };
                    }
                    enterTwoFactor(data);
                    btn.disabled = false;
                    return;
                }
                if (data.ok) {
                    if (fields.action === 'user_login') {
                        lastCredential = { id: fields.username, password: fields.password };
                    }
                    if (fields.action !== 'kiosk_login') await storeCredential();
                    window.location = data.redirect;
                    return;
                }
                show(data.error || 'Login failed.');
            } catch {
                show('Network error — try again.');
            }
            btn.disabled = false;
        });
    });

    /* ---- auto sign-in with a previously saved credential ---- */

    const userForm = document.getElementById('form-user');
    const params = new URLSearchParams(location.search);

    if (twofaForm && !twofaForm.hidden) {
        // The page was served mid-login (reload, or arriving from setup.php).
        startCooldown(twofaForm.dataset.resendIn);
    } else if (params.has('loggedout')) {
        // After an explicit logout, don't silently sign the user back in.
        if (supportsCreds) navigator.credentials.preventSilentAccess();
    } else if (supportsCreds && userForm && !userForm.hidden) {
        (async () => {
            try {
                const cred = await navigator.credentials.get({ password: true, mediation: 'optional' });
                if (!cred || cred.type !== 'password') return;
                lastCredential = { id: cred.id, password: cred.password };
                const data = await submitLogin({
                    action: 'user_login',
                    username: cred.id,
                    password: cred.password,
                    remember: '1',      // signing in from a stored credential implies a trusted device
                });
                if (data.ok && data.twofa) enterTwoFactor(data);
                else if (data.ok) window.location = data.redirect;
            } catch { /* nothing saved, or the user dismissed the chooser */ }
        })();
    }
})();
