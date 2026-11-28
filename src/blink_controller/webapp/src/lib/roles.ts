// The hub's ordered role model (hub/blink_hub/auth.py ROLES, kents_plan_v02 2.2): viewer < family < admin.
// The hub enforces every rule; the app only hides what a role cannot do, so nobody meets a button that fails.

export const ROLES = ['viewer', 'family', 'admin'] as const;
export type RoleName = (typeof ROLES)[number];

export function roleRank(role: string | null | undefined): number {
  return ROLES.indexOf((role ?? '') as RoleName);
}

/** The role is the given one or higher. An unknown role allows nothing. */
export function atLeast(role: string | null | undefined, minimum: RoleName): boolean {
  const rank = roleRank(role);
  return rank >= 0 && rank >= roleRank(minimum);
}

/**
 * The lowest role for each thing the app offers. Mirrors the hub's routes (tests/test_access.py,
 * EXPECTED_ROLES); a change there is made here too.
 */
export const NEEDS = {
  review: 'viewer',
  live: 'viewer',
  snapshot: 'family',
  pin: 'family',
  snooze: 'family',
  export: 'family',
  talk: 'family',
  delete: 'admin',
  settings: 'admin',
  activity: 'admin',
  /** Notifications: everyone's devices (GET /push/subs answers an admin with all of them). */
  pushDevicesAll: 'admin',
} as const satisfies Record<string, RoleName>;

export type Ability = keyof typeof NEEDS;

export function can(role: string | null | undefined, what: Ability): boolean {
  return atLeast(role, NEEDS[what]);
}

/** One line per role, for the People settings and the "not for you" notes. */
export const ROLE_TEXT: Record<RoleName, string> = {
  viewer: 'Viewer: sees cameras, the timeline and events, plays clips, opens live view, marks events reviewed.',
  family: 'Family: also asks for a snapshot, keeps (pins) clips, snoozes alerts, exports and talks through the doorbell.',
  admin: 'Admin: everything, including deleting clips, rules, cameras, people and the system settings.',
};
