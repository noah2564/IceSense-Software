<?php
/**
 * User levels (roles).
 *
 * One role per account, ranked by AUTH_ROLES in config.php. Everything here
 * compares *ranks*, never role names, so renaming a level or slotting a new
 * one in between never breaks a guard.
 *
 *   role_rank('editor')      40
 *   role_label('editor')     'Editor'
 *   role_is_admin('admin')   true — reaches the admin panel
 */

require_once __DIR__ . '/../config.php';

/** Every configured role, lowest rank first: key => ['rank' => int, 'label' => string]. */
function roles(): array
{
    static $roles = null;
    if ($roles !== null) return $roles;

    $roles = [];
    foreach (AUTH_ROLES as $key => $def) {
        $roles[(string)$key] = [
            'rank'  => (int)($def[0] ?? 0),
            'label' => (string)($def[1] ?? $key),
        ];
    }
    uasort($roles, fn(array $a, array $b) => $a['rank'] <=> $b['rank']);
    return $roles;
}

function role_exists(?string $role): bool
{
    return $role !== null && isset(roles()[$role]);
}

/** Rank of a role. Anything not in AUTH_ROLES (a level you deleted) is 0. */
function role_rank(?string $role): int
{
    return roles()[$role]['rank'] ?? 0;
}

function role_label(?string $role): string
{
    if (role_exists($role)) return roles()[$role]['label'];
    return ($role ?? '') !== '' ? $role . ' (unknown level)' : 'none';
}

/** Role given to new accounts. Falls back to the lowest level if misconfigured. */
function role_default(): string
{
    if (role_exists(AUTH_DEFAULT_ROLE)) return AUTH_DEFAULT_ROLE;
    return (string)(array_key_first(roles()) ?? 'user');
}

/** The highest configured level — used for the first (and rescue) admin. */
function role_top(): string
{
    $keys = array_keys(roles());
    return (string)($keys ? end($keys) : 'admin');
}

/** True when this level reaches the admin panel. */
function role_is_admin(?string $role): bool
{
    return role_rank($role) >= AUTH_ADMIN_MIN_RANK;
}

/** Role keys at or above the admin threshold — for "who is an admin" queries. */
function admin_role_keys(): array
{
    return array_keys(array_filter(roles(), fn(array $r) => $r['rank'] >= AUTH_ADMIN_MIN_RANK));
}

/**
 * Levels an account of $actorRank may hand out. Nobody can grant a level
 * above their own, so lowering AUTH_ADMIN_MIN_RANK can never let a manager
 * promote themselves to administrator.
 */
function assignable_roles(int $actorRank): array
{
    return array_filter(roles(), fn(array $r) => $r['rank'] <= $actorRank);
}

/** The level a kiosk session counts as. A shared device token never gets admin. */
function kiosk_role(): string
{
    $lowest = (string)(array_key_first(roles()) ?? '');
    if (!role_exists(KIOSK_ROLE) || role_is_admin(KIOSK_ROLE)) return $lowest;
    return KIOSK_ROLE;
}
