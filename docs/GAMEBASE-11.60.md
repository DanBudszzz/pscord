# Game Base card on FW 11.60 — reverse-engineering notes

Status: **RE phase**. No hook changes merged; nothing uploaded. The existing
`hbc_patch.c` targets a different action-cards revision and cannot be ported by
renaming anchors.

## Why the card is missing

The Hermes hook installs fine and captures HBC bundles. The failure is in
`hbc_patch.c`: its NPXS40036 detection gate needs **CTA ≥ 3** or **MODEL ≥ 4**
exact-string anchors. On the FW 11.60 bundle those strings were renamed, so the
gate scores `CTA 0/3, MODEL 1/4` and the bundle is skipped (`skipped non-AC HBC`).

Nothing is wrong with the hook, the daemon, or `gamebase.on`.

## The bundle

- Captured as `9e6e366f3b051898.hbc` (3,267,680 B) in `/data/ps5discord/hbc/`.
- It is the Game Base action-cards app: contains `ActionCard`,
  `ActionCardChat`, `ActionCardVoiceChatInfo`, `ActionCardRealTimeCommunication`,
  `PopupCTA`, `MenuListItemPS`, `VoiceChatTile`, React (`useState`, `jsx`).
- Other captured bundles (`93cdc134`, `08caf4f6`, `8164745d`, `b4c6fb8c`) are
  Messages/party/voice routes, not the voice card.

## Anchor deltas (old code → 11.60)

| `hbc_patch.c` anchor | 11.60 bundle |
| --- | --- |
| `RealTimeCommunicationCard` | `ActionCardRealTimeCommunication` (id 3077) |
| `exit-party-cta-button` | `interactCta` (161), `getJoinableInteractCta` (15886) |
| `option-cta-button` | `cta-button` (5701) |
| `isAudioBalanceMenuVisible` | *absent* |
| `toggleChannelMute` | present (12139) |
| `audio-balance` | *absent*; `game-chat-audio` (1897), `audioOut` (1898) |
| `mute-channel` | *absent*; `inGameChatMuteSetting` (2433) |

## Function map (string IDs from this bundle)

| fn | frame/env | role |
| --- | --- | --- |
| 18977 | 14/1 | factory creating 18985; builds `getJoinableInteractCta`, party data |
| 18985 | 27/0 | builds declarative descriptors `{type:'ActionCardVoiceChatInfo'|'ActionCardRealTimeCommunication', param:{…}}` and `interactCta` |
| 1274 | 19/0 | `ActionCardVoiceChatInfo` navigate handler |
| 1275 | 18/0 | `ActionCardRealTimeCommunication` navigate handler |
| 6113 | 14/0 | `data → {channelId, channelType, VoiceChat, toggleChannelMute}` |
| 3734 | 13/0 | channel member mute logic |
| 13104 | 17/0 | generic `PopupCTA` wrapper (props `cta`, `style`) |
| 13132 | 37/9 | `VoiceChatTile` container/propTypes (passes `menuItems` through; default `[]`) |
| 13150 | 28/3 | `VoiceChatTile` propTypes: `menuItems = arrayOf(shape({key,label,onSelect,itemType}))` |
| 13151 | 22/2 | `VoiceChatTile` render (options/popup menu) |
| 13155 | 34/17 | `VoiceChatTile` render body (`menuItems`, `useCallback`, `jsxs`) |
| 13156 | 11/0 | `array.map(F13157)` |
| 13157 | 22/1 | item → `MenuListItemPS.Button` (`key,label,onSelect,testID,onPress`) |

## Model difference

- Old design: a `buttons` array of `{Component, key}` React items; Hook 2 splices
  `{Component: DngGoLive, key:'dng-go-live'}` and Hook 1 passes env slots to
  `__dngVcInit` so the prelude can resolve React/UI/jsx/require/`useChannel`.
- 11.60: the card is **declarative** (`ActionCardRealTimeCommunication` /
  `ActionCardVoiceChatInfo` descriptors with `type`/`param`), and the interactive
  menu is `VoiceChatTile` + `menuItems` (`{key,label,onSelect,itemType}`) rendered
  as `MenuListItemPS.Button`. The old `more`/`map`/`audio-balance`/`mute-channel`
  masks have no match.

## Proposed 11.60 injection (not yet implemented)

1. Keep Hook 1: capture the action-cards factory env (React/UI/jsx/require) and
   install the prelude. The prelude still needs a `useChannel`-equivalent.
2. Add a **menu-item hook** instead of the old buttons hook: when the voice card
   is for a DISCORD channel, append
   `{key:'dng-go-live', label:'Go Live', onSelect: <post to 127.0.0.1:9191>}`
   to `menuItems` before `F13156.map(F13157)`.
3. Adapt the prelude: produce a menu item/`MenuListItemPS.Button` (not a
   `PopupCTA`), and source channel type from the tile props (`VoiceChatTile`
   receives channel/member data) rather than a global `useChannel`.

## Findings update (menu provenance)

- `VoiceChatTile` receives `menuItems` as **props** and only threads them
  through: fn 13145 (member section) passes `menuItems` straight to the tile;
  fn 13151/13155 render them; fn 13156 does `items.map(F13157)`; fn 13157 turns
  one item into `MenuListItemPS.Button`.
- **No function in this bundle constructs the item objects.** The only functions
  mentioning `key`/`label`/`onSelect`/`itemType`/`menuItems` together are the
  propTypes declarations (13132, 13150, 13154). A search for
  `onSelect`+`toggleChannelMute` / `channelType` / `isEnableKickout` returns
  nothing but propTypes.
- Conclusion: on 11.60 the action-card menu is built **outside this HBC** (native
  Game Base host or another bundle). The old "splice a React item into the
  buttons array" injection point does not exist here.

## Open questions

- Whether `ActionCardRealTimeCommunication` is rendered by this bundle or by the
  native host (fn 1275 is only a navigate handler; fn 18985 only builds
  descriptors).
- If the render path is host-side, JS injection into the card is not possible
  from this bundle and a different integration surface is required.

## Risks

- The earlier `gamebase.restart` route **kernel-panicked** the console during a
  SceShellUI respawn storm. Do not automate shell restarts.
- Any new hook needs staged, approval-gated on-console testing.
