/** A small bell, drawn inline so nothing is fetched and it takes the text colour. */
export function BellIcon({ size = 20 }: { size?: number }) {
  return (
    <svg width={size} height={size} viewBox="0 0 24 24" aria-hidden="true" focusable="false" fill="currentColor">
      <path d="M12 2a1.5 1.5 0 0 0-1.5 1.5v.6A6.5 6.5 0 0 0 5.5 10.5v3.2l-1.6 2.4a1 1 0 0 0 .83 1.55h14.54a1 1 0 0 0 .83-1.55l-1.6-2.4v-3.2a6.5 6.5 0 0 0-5-6.4v-.6A1.5 1.5 0 0 0 12 2Zm0 20a2.8 2.8 0 0 0 2.7-2H9.3A2.8 2.8 0 0 0 12 22Z" />
    </svg>
  );
}
