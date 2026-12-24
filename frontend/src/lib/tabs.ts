export const TABS = [
  { id: 'todo', label: 'What to do' },
  { id: 'overview', label: 'Overview' },
  { id: 'customers', label: 'Customers' },
  { id: 'health', label: 'Model health' }
] as const;

export type TabId = (typeof TABS)[number]['id'];

/** An unknown or missing ?tab= value opens "What to do". */
export const toTab = (value: string | null | undefined): TabId =>
  TABS.find((t) => t.id === value)?.id ?? 'todo';
