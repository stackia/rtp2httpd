# FCC IP Documentation Sync Memory

## Processing Checkpoint

last_processed_comment_date: 2026-12-31T06:51:01Z

## Document Paths

- Chinese FCC summary document: `docs/reference/cn-fcc-collection.md`
- English version: `docs/en/reference/cn-fcc-collection.md`

## FCC Address Characteristics

All FCC addresses, whether public or private, are usually usable only inside the specified
province, region, or operator network. When adding entries, include province, city, and ISP
information whenever possible.

## Common Ports and Platforms

- 8027: Huawei platform
- 15970: ZTE/FiberHome platform
- 7777: Shanghai Telecom specific
- 554: RTSP port, used by special Jiangsu Telecom channels

## Document Format

Group by province, then by ISP: China Telecom, China Unicom, China Mobile. Within the same
province and ISP, list addresses without city annotations first, then addresses with city
annotations.

```markdown
## Province

- 电信：
  - `IP:port`
  - `IP:port`（City）
```

## Classification Lessons

- Comments containing fields such as `ChannelFCCIP`, `ChannelFCCPort`, and `FCCEnable` are usually packet-capture shares and actionable.
- "部分频道不支持 FCC" for 4K or carousel channels is normal behavior, not an address failure. Do not remove addresses for that alone.
- Some FCC servers redirect to other IPs for load balancing. This is normal behavior.

## Update Log

- 2026-12-31: Reviewed 1 new comment. Added Sichuan Chengdu Telecom `182.139.235.40:8027` to both languages (xianglongwei, 8246878706, 2026-12-31; captured 2026-12-29). The report omits the ISP; China Telecom is from the APNIC registration (CHINANET-SC). Still pending: Beijing Telecom address request (haasli, 7993110920, 2026-12-23), no address provided.
- 2026-12-28: Reviewed 2 new comments. Added Sichuan Meishan Telecom `171.211.187.170:8027` to both languages (araleyo, 8137178797, 2026-12-28, edit reviewed at 02:51:32Z). Pending: Beijing Telecom address request (haasli, 7993110920, 2026-12-23), no address provided.
- 2026-12-09: Processed 8 new comments after checkpoint. Added Zhejiang Jiaxing Telecom `60.163.5.109:8027` (comment ID 6718184438, wzbbstx; reaction added) and Anhui Telecom `61.132.164.136:8027` (Huawei platform; comment IDs 7457547081 & 7457552589, alect001; reaction added to 7457547081). Resolved previous pending Anhui Telecom `117.71.18.200:15970` report: confirmed working for ZTE platform by alect001 (comment IDs 7216988004, 7457547081, 7457552589). Other comments: Tianjin Unicom packet-capture reply showing `FCCEnable="0"` (comment ID 6675769477, zhangxuri198); Sichuan Suining Telecom `182.138.3.103:15970` troubleshooting question with FMT=3 `result=1` server response and no channel context (comment ID 7061585152, snchrome; entry preserved); Hebei Qinhuangdao Telecom address request (comment ID 7239806097, 57068368) and doc link reply (comment ID 7240017766, alect001). English doc synced.
- 2026-11-02: Processed 3 new comments after checkpoint. Added Guangdong Shenzhen Telecom `183.59.160.198:8027` (comment ID 5559781464, Sauhun; reaction added). Other comments: Liaoning Fuxin Unicom DHCP xid/Option60 auth discussion quoting documented `218.24.21.133:15970` (comment ID 5827025079, no address change). Pending: Anhui Telecom `117.71.18.200:15970` single timeout report with no city or channel context (comment ID 6553246472, dominicx); entry preserved pending more reports. English doc synced.
- 2026-08-18: Processed 5 new comments after checkpoint. Added Hebei Cangzhou Unicom `10.7.60.172:8027` (comment ID 5173901434, reaction added). Extended Sichuan Telecom `182.138.3.103:15970` city annotation from Suining to Suining/Nanchong (comment ID 5291949443, reaction added). Other comments: Tianjin Unicom/Shandong Telecom address request; duplicate Qingdao Telecom `150.138.8.132:8027` plus Tai'an regional non-working note (expected locality, not decommission); duplicate Liaoning Unicom `218.24.21.133:15970` with DHCP Option60 screenshot. English doc synced.
- 2026-07-25: Processed 2 new comments, both actionable. Added Sichuan Suining Telecom `182.138.3.103:15970` (comment ID 5003576424) and Hebei Langfang Unicom `10.7.70.172:8027` plus new Hebei China Mobile entry `192.168.247.9:8027` (comment ID 5058826265). Reactions added to both; English doc synced.
- 2026-06-24: Processed 4 new comments. Added Hebei Shijiazhuang Unicom `10.7.10.172:8027` (comment ID 4747788138, reaction added). Other comments: one already documented Hubei Enshi Telecom entry, one Heilongjiang packet-capture question with FCC disabled, and one Tianjin Mobile FCC troubleshooting question.
- 2026-06-17: Processed 1 new comment. No update: Hubei Enshi Telecom `121.60.255.120:15970` (comment ID 4694053536) was already documented at province level; Qianjiang redirect to `121.60.193.229` is normal load-balancing behavior.
- 2026-06-12: Processed 3 new comments. Added Guangxi Hezhou/Wuzhou Telecom `124.226.158.81:8027` (comment ID 4658533810). Other comments: one Shanghai Unicom packet-capture question with empty `ChannelFCCIP`, and one Jilin Changchun Telecom address request.
- 2026-05-05: Processed 2 new comments. Added Zhejiang Huzhou Telecom `115.208.248.108:8027` (comment ID 4376934403, reaction added). One Chengdu CCTV13 entry (`118.123.55.74:8027`) was already documented.
- 2026-05-04: Processed 7 new comments. Added Guangdong Foshan Telecom `183.59.144.166:8027` (comment ID 4143424499). Other comments: one already documented Baoding entry with reaction added, one already documented Chengdu CCTV13 entry, one Tianjin Unicom inquiry, one Shandong Yantai inquiry/single-point non-working report with no Yantai Unicom doc entry, one Shanghai Telecom timeout note where `124.75.25.211` was confirmed working by another user, and one Shanghai Telecom rebuttal to the timeout report.
- 2026-03-16: Processed 1 new comment (ID: 4065999085). Added Hebei Baoding Telecom `192.168.72.20:8027`.
- 2026-03-15: Processed 1 new comment (ID: 4060432457). Added Sichuan Yibin Telecom `182.134.43.42:8027`.
- 2026-03-12: Processed 1 new comment (ID: 4039072693). No update: Guizhou Telecom `10.255.5.32:8027` was already documented.
- 2026-03-09: Processed 3 new comments (IDs: 3988244004, 3994879570, 4018542569), 108 total comments. No update: Shandong Weifang/Heze Unicom addresses were already documented; Zhejiang Hangzhou Telecom was troubleshooting context.
- 2026-03-08: Processed all 105 comments. Added 8 addresses: Zhejiang Wenzhou 4, Hunan Shaoyang 1, Henan Unicom 2, Hebei Telecom 1; annotated Hebei Telecom Tangshan.
- 2026-03-03: Processed 1 new comment (ID: 3988244004). Added Shandong Weifang Unicom `60.210.139.78:8027`.
