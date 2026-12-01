// The title bar opens one menu at a time: the account menu or the download manager.
export const HEADER_MENUS = ['account', 'downloads'] as const;
export type HeaderMenu = typeof HEADER_MENUS[number];

const HEADER_MENU_TRIGGER_ATTRIBUTE = 'data-header-menu-trigger';
// Marks the button that opens a header menu. An open menu lets a pointer or focus event on
// another menu's trigger through, so the menus swap instead of both closing.
export const headerMenuTrigger = (menu: HeaderMenu): Record<string, HeaderMenu> => ({ [HEADER_MENU_TRIGGER_ATTRIBUTE]: menu });
export const headerMenuTriggerSelector = (menu: HeaderMenu): string => `[${HEADER_MENU_TRIGGER_ATTRIBUTE}="${menu}"]`;
