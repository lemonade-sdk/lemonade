import { isNexusGrantList, isOneOf, NEXUS_ROUTE_FAMILY_NAME, nexusAccountController, NexusRequestError, type NexusGrant } from './nexus';
import { HTTP_METHODS, NEXUS_ROUTES, type HttpMethod } from './protocol';

// lemond builds without the route catalog answer 404 here; newer lemond always serves it.
export const isNexusRouteCatalogMissing = (error: unknown): boolean => error instanceof NexusRequestError && error.status === 404;

export const NEXUS_ROLES = ['admin', 'moderator', 'user'] as const;
export type NexusRole = typeof NEXUS_ROLES[number];
export const isNexusRole = isOneOf(NEXUS_ROLES);
export const NEXUS_ROLE_LABELS: Record<NexusRole, string> = { admin: 'Admin', moderator: 'Moderator', user: 'User' };
export const NEXUS_ROUTE_POLICIES = ['enforced', 'unavailable'] as const;
export type NexusRoutePolicy = typeof NEXUS_ROUTE_POLICIES[number];
const isNexusRoutePolicy = isOneOf(NEXUS_ROUTE_POLICIES);
export const NEXUS_ROUTE_METHODS = HTTP_METHODS;
export type NexusRouteMethod = HttpMethod;
const isNexusRouteMethod = isOneOf(NEXUS_ROUTE_METHODS);
const ABSOLUTE_PATH_PREFIX = '/';
const INVALID_ROUTE_PERMISSIONS = 'The server returned an invalid route permission list.';
export interface NexusRoutePermission {
  family: string;
  method: NexusRouteMethod;
  paths: string[];
  roles: NexusRole[];
}
export interface NexusRoutePermissions {
  catalog_version: number;
  route_policy: NexusRoutePolicy;
  roles: { id: NexusRole; permissions: NexusGrant[] }[];
  routes: NexusRoutePermission[];
}
const strings = (value: unknown): value is string[] => Array.isArray(value) && value.every(item => typeof item === 'string');

export async function getNexusRoutePermissions(): Promise<NexusRoutePermissions> {
  const controller = await nexusAccountController();
  const value = await controller.request<NexusRoutePermissions>(NEXUS_ROUTES.routePermissions);
  if (!value || !Number.isSafeInteger(value.catalog_version) || !isNexusRoutePolicy(value.route_policy) ||
      !Array.isArray(value.roles) || value.roles.length !== NEXUS_ROLES.length ||
      !NEXUS_ROLES.every(id => value.roles.filter(role => role?.id === id && isNexusGrantList(role.permissions)).length === 1) ||
      !Array.isArray(value.routes) || !value.routes.every(route => route && typeof route.family === 'string' && NEXUS_ROUTE_FAMILY_NAME.test(route.family) &&
        isNexusRouteMethod(route.method) &&
        strings(route.paths) && route.paths.length > 0 && route.paths.every(path => path.startsWith(ABSOLUTE_PATH_PREFIX)) &&
        Array.isArray(route.roles) && route.roles.every(isNexusRole))) {
    throw new Error(INVALID_ROUTE_PERMISSIONS);
  }
  return value;
}
