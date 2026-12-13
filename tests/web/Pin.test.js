import { flushPromises, mount } from '@vue/test-utils'
import { expect, it, vi } from 'vitest'

vi.mock('../../src_assets/common/assets/web/fetch_utils', () => ({ apiFetch: vi.fn() }))
vi.mock('../../src_assets/common/assets/web/Navbar.vue', () => ({ default: { template: '<div />' } }))

import { apiFetch } from '../../src_assets/common/assets/web/fetch_utils'
import Pin from '../../src_assets/common/assets/web/Pin.vue'

it('allows cancellation but prevents a second PIN after approval', async () => {
  const t = key => key
  const pairing = { id: 'test-request', name: 'Tablet', awaiting_pin: true }
  apiFetch.mockResolvedValue({ ok: true, json: async () => ({ pairings: [pairing] }) })
  const wrapper = mount(Pin, { global: { mocks: { $t: t }, provide: { i18n: { t } } } })
  try {
    await flushPromises()
    const submit = wrapper.get('button[type="submit"]')
    expect(submit.element.disabled).toBe(false)
    apiFetch.mockResolvedValue({
      ok: true,
      json: async () => ({ pairings: [{ ...pairing, awaiting_pin: false }] }),
    })
    await wrapper.vm.loadPendingPairings()
    expect(submit.element.disabled).toBe(true)
    apiFetch.mockClear()
    await wrapper.get('form').trigger('submit')
    expect(apiFetch).not.toHaveBeenCalled()
    apiFetch.mockResolvedValueOnce({ json: async () => ({ status: true }) })
    await wrapper.get('button[type="button"]').trigger('click')
    await flushPromises()
    expect(apiFetch).toHaveBeenCalledWith('./api/pin', expect.objectContaining({
      method: 'DELETE',
      body: JSON.stringify({ pairing_id: pairing.id }),
    }))
  } finally {
    wrapper.unmount()
  }
})
