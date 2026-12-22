import { render, screen, waitFor } from '@testing-library/svelte';
import userEvent from '@testing-library/user-event';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { appSnackbar } from '../../../lib/components/snackbar.svelte.js';
import { HubError } from '../../../lib/services/http';
import { mockHubHttp } from '../../../test/mock-hub-http';
import type { IconPickerHttp } from '../../../lib/components/IconPicker.svelte';
import HaIconsSection, { shownLevels } from './HaIconsSection.svelte';

function renderSection(options: { devices?: unknown[]; icons?: Record<string, string> }) {
  let icons = { ...(options.icons ?? {}) };
  const http = mockHubHttp(
    async (path) => {
      if (path === '/api/devices') return { devices: options.devices ?? [] };
      if (path === '/api/ha-bridge/icons') return { ok: true, icons };
      throw new HubError('http', 'not here', { status: 404 });
    },
    async (path, body) => {
      if (path !== '/api/ha-bridge/icons') throw new HubError('http', 'not here', { status: 404 });
      const set = (body as { icons: Record<string, string> }).icons;
      icons = { ...icons, ...set };
      for (const [key, value] of Object.entries(icons)) if (!value) delete icons[key];
      return { ok: true, icons };
    },
  );
  const pickerHttp = {
    baseUrl: '',
    get: vi.fn(async (path: string) =>
      path === '/api/icons' ? ['bulb_on.png', 'plug_on.png'] : [],
    ),
    post: vi.fn(),
    request: vi.fn(),
    getBlob: vi.fn(),
  };
  render(HaIconsSection, {
    props: { http, pickerHttp: pickerHttp as unknown as IconPickerHttp },
  });
  return { http };
}

afterEach(() => {
  appSnackbar().clear();
  vi.restoreAllMocks();
});

describe('HaIconsSection', () => {
  it('lists the Home Assistant row and the kinds the Hub exports', () => {
    expect(shownLevels(['cover', 'light', 'climate']).map((level) => level.id)).toEqual([
      'homeassistant',
      'ha_light',
      'ha_cover',
    ]);
  });

  it('shows nothing without Home Assistant devices', async () => {
    const { http } = renderSection({ devices: [{ id: '1', name: 'TV', type: 'IR' }] });
    await waitFor(() => expect(http.get).toHaveBeenCalledWith('/api/devices'));
    expect(screen.queryByText('Home Assistant icons')).toBeNull();
  });

  it('shows the chosen icon and goes back to the standard one', async () => {
    const { http } = renderSection({
      devices: [
        { id: '11', name: 'LED-Hol', type: 'HomeAssistant', group: 'light' },
        { id: '16', name: 'Roleta', type: 'HomeAssistant', group: 'cover' },
      ],
      icons: { ha_light: 'custom_lamp.png' },
    });
    expect(await screen.findByText('Home Assistant icons')).toBeTruthy();
    expect(screen.getByText('Home Assistant row')).toBeTruthy();
    expect(screen.getByText('Covers')).toBeTruthy();
    expect(screen.getAllByText('Standard icon')).toHaveLength(2);
    const images = [...document.querySelectorAll('img')].map((img) => img.getAttribute('src'));
    expect(images).toEqual([
      '/assets/icons/home.png',
      '/assets/icons/custom_lamp.png',
      '/assets/icons/blinds_on.png',
    ]);

    await userEvent.click(screen.getByRole('button', { name: 'Default' }));
    await waitFor(() =>
      expect(http.post).toHaveBeenCalledWith('/api/ha-bridge/icons', { icons: { ha_light: '' } }),
    );
    await waitFor(() => expect(screen.getAllByText('Standard icon')).toHaveLength(3));
  });

  it("saves the icon picked in the Hub's icons for that kind", async () => {
    const { http } = renderSection({
      devices: [{ id: '18', name: 'Ventilator Baie', type: 'HomeAssistant', group: 'fan' }],
    });
    await userEvent.click(await screen.findByRole('button', { name: /Fans/ }));
    await userEvent.type(await screen.findByRole('searchbox'), 'plug_on');
    const plug = await waitFor(() => {
      const tile = screen
        .getAllByRole('radio')
        .find((input) => (input as HTMLInputElement).value === 'plug_on.png');
      expect(tile).toBeTruthy();
      return tile!;
    });
    await userEvent.click(plug);
    await waitFor(() =>
      expect(http.post).toHaveBeenCalledWith('/api/ha-bridge/icons', {
        icons: { ha_fan: 'plug_on.png' },
      }),
    );
    expect([...document.querySelectorAll('img')].map((img) => img.getAttribute('src'))).toContain(
      '/assets/icons/plug_on.png',
    );
  });
});
