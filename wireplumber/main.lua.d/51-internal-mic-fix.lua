-- ALC256: real internal mic is pin 0x1b ("Internal Mic 1", enum idx 2);
-- ACP selects dead pin 0x13. Disable ACP + soft-mixer for this card so
-- nothing forces the dead pin or re-mutes on mixer changes.
table.insert(alsa_monitor.rules, {
  matches = {
    {
      { "device.name", "matches", "alsa_card.pci-0000_03_00.6" },
    },
  },
  apply_properties = {
    ["api.alsa.use-acp"] = "false",
    ["api.alsa.soft-mixer"] = "true",
  },
})
