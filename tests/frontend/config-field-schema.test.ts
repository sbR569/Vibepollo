import { getConfigFieldDefinition } from '@web/configs/configFieldSchema';

const baseContext = {
  t: (key: string) => key,
  platform: 'windows',
  metadata: {},
};

describe('configFieldSchema', () => {
  test.each([0, 1, '0', '1'])(
    'keeps back_button_timeout as a number field for %p',
    (currentValue) => {
      expect(
        getConfigFieldDefinition('back_button_timeout', {
          ...baseContext,
          defaultValue: -1,
          currentValue,
        }).kind,
      ).toBe('number');
    },
  );

  test('anchors known fields to the default type instead of the live edited value', () => {
    expect(
      getConfigFieldDefinition('system_tray', {
        ...baseContext,
        defaultValue: true,
        currentValue: '0',
      }).kind,
    ).toBe('checkbox');

    expect(
      getConfigFieldDefinition('remember_me_refresh_token_ttl_seconds', {
        ...baseContext,
        defaultValue: 604800,
        currentValue: 'enabled',
      }).kind,
    ).toBe('number');
  });

  test('falls back to the current value when no default is available', () => {
    expect(
      getConfigFieldDefinition('unknown_number_key', {
        ...baseContext,
        currentValue: 1,
      }).kind,
    ).toBe('number');

    expect(
      getConfigFieldDefinition('unknown_bool_key', {
        ...baseContext,
        currentValue: 'enabled',
      }).kind,
    ).toBe('checkbox');
  });

  test.each([
    'frame_limiter_enable',
    'frame_limiter_disable_vsync',
    'rtx_hdr',
    'rtx_hdr_force_sdr',
  ])('allows override rendering to force %s through the checkbox path', (settingKey) => {
    expect(
      getConfigFieldDefinition(settingKey, {
        ...baseContext,
        kind: 'checkbox',
        defaultValue: 'enabled',
        currentValue: 'disabled',
      }).kind,
    ).toBe('checkbox');
  });

  test.each([
    'amd_quality',
    'amd_vbaq',
    'amd_av1_screen_content',
    'amd_av1_latency_mode',
  ])('renders %s as an auto-capable select', (settingKey) => {
    // currentValue stays undefined so ensureIncludesCurrentValue cannot append
    // 'auto' as a fallback — the option must come from the select definition.
    const field = getConfigFieldDefinition(settingKey, {
      ...baseContext,
      defaultValue: 'auto',
      currentValue: undefined,
    });

    expect(field.kind).toBe('select');
    expect(field.options?.map(({ value }) => value)).toContain('auto');
  });

  test('amd_rc has no auto option — the backend has no auto branch for it', () => {
    const field = getConfigFieldDefinition('amd_rc', {
      ...baseContext,
      defaultValue: 'vbr_latency',
      currentValue: undefined,
    });

    expect(field.kind).toBe('select');
    expect(field.options?.map(({ value }) => value)).not.toContain('auto');
  });

  test('offers the legacy QSV encoder as an explicit choice', () => {
    // quicksync_legacy is never probed automatically, so the dropdown is the
    // only way a user can roll back to the FFmpeg path.
    const field = getConfigFieldDefinition('encoder', {
      ...baseContext,
      metadata: { has_intel_gpu: true, has_nvidia_gpu: false, has_amd_gpu: false },
      defaultValue: '',
      currentValue: undefined,
    });

    const values = field.options?.map(({ value }) => value) ?? [];
    expect(values).toContain('quicksync');
    expect(values).toContain('quicksync_legacy');
  });

  test('renders qsv_rate_control as an auto-capable select', () => {
    const field = getConfigFieldDefinition('qsv_rate_control', {
      ...baseContext,
      defaultValue: 'auto',
      currentValue: undefined,
    });

    expect(field.kind).toBe('select');
    // Every value here must be one config.cpp's rate_control_from_view parses;
    // an unparsed value silently falls back to the oneVPL default.
    expect(field.options?.map(({ value }) => value)).toEqual([
      'auto',
      'cbr',
      'vbr',
      'qvbr',
      'icq',
      'vcm',
      'cqp',
      'la',
      'la_icq',
    ]);
  });

  test.each([
    ['qsv_qvbr_quality', 1, 51],
    ['qsv_lookahead_depth', 0, 100],
    ['qsv_ltr_frames', 0, 4],
    ['qsv_async_depth', 1, 4],
    ['qsv_max_frame_size_mode', 0, 10],
    ['qsv_win_brc', 0, 500000],
  ])('bounds %s to the range the encoder accepts', (settingKey, min, max) => {
    const field = getConfigFieldDefinition(settingKey as string, {
      ...baseContext,
      kind: 'number',
    });

    expect(field.kind).toBe('number');
    expect(field.min).toBe(min);
    expect(field.max).toBe(max);
  });

  test('offers every qsv_preset option the parser accepts', () => {
    const field = getConfigFieldDefinition('qsv_preset', {
      ...baseContext,
      defaultValue: 'medium',
      currentValue: undefined,
    });

    const values = field.options?.map(({ value }) => value) ?? [];
    // config.cpp accepts veryslow..veryfast; "slowest" is kept as an alias.
    expect(values).toContain('veryfast');
    expect(values).toContain('medium');
    expect(values).toContain('slowest');
  });

  test('exposes every native AMF quality preset', () => {
    const field = getConfigFieldDefinition('amd_quality', {
      ...baseContext,
      defaultValue: 'balanced',
      currentValue: 'balanced',
    });

    expect(field.options?.map(({ value }) => value)).toEqual([
      'auto',
      'speed',
      'balanced',
      'quality',
    ]);
  });
});
