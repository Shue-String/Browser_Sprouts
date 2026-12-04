/** Escape text for use inside HTML or SVG markup, element content and double-quoted attributes alike. */
export function escapeHtml(s: string): string {
  return s.replace(/[&<>"]/g, c => (c === '&' ? '&amp;' : c === '<' ? '&lt;' : c === '>' ? '&gt;' : '&quot;'));
}
