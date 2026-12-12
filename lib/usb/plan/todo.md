# TODO до релиза UCSI v1

Что осталось доделать, чтобы связку `lib/usb` (UcsiPpm) + `lib/usb_v2` (UsbPd) +
`applications/services/pd` + UCSI-окно в `i2c_negotiator` можно было назвать
первой версией. Собрано 2026-10-01 по коду, планам и TODO-меткам; по мере
закрытия пунктов — удалять их отсюда, а не помечать выполненными.

Что уже проверено с реальным хостом: Linux `ucsi`-драйвер через окно 0x0500
в `i2c_intercom` поднимается, init-последовательность проходит, role swap
работает.

Легенда: 🔴 блокирует релиз, 🟡 нужно для честного v1, 🟢 можно после.

---

## 1. Обязательные UCSI-команды, которых нет 🟢

В [`commands.md`](commands.md) помечены MUST, в `ucsi_ppm_cmd.c` падают в
`default` и отвечают Not Supported. Хост у нас — стандартный Linux-драйвер
`ucsi`, и проверка по его исходникам (2026-10-14) показала, что ни одну из
них он при нашем GET_CAPABILITY не шлёт, поэтому для v1 они не блокируют:

- [ ] **SET_SINK_PATH (0x1C)** — драйвер не шлёт никогда.

Если понадобится полная спековая комплектность (другой OPM, сертификация),
все небольшие.

## 2. Policy Engine 🟡

- [ ] 🟡 **GET_ERROR_STATUS от Linux всегда читает 0.** `handle_ack_cc_ci`
      обнуляет `error_info` на ACK команды с Error Indicator
      ([`architecture.md`](architecture.md) §9), а драйвер `ucsi` ACK-ает
      провалившуюся команду внутри `ucsi_run_command` и только потом шлёт
      GET_ERROR_STATUS (`ucsi_send_command_common` → `ucsi_read_error`,
      проверено по flipper-linux-kernel 2026-12-12). В dmesg остаётся
      «unknown error 0» вместо причины. Очищать Error Information по
      GET_ERROR_STATUS и PPM_RESET, не по ACK.
- [ ] 🟢 **Negotiated Power Level Change notification** не поднимается ни
      одной ролью: после SET_POWER_LEVEL (sink или source) и после Request
      партнёра с другим уровнем OPM узнаёт о новом RDO только из
      GET_CONNECTOR_STATUS. Linux ucsi на это уведомление не подписан.
- [ ] 🟢 **Attention получает NAK.** `pe_reply_vdm_nak` отвечает на любой
      структурный VDM-запрос, а Attention (PD R3.2 §6.4.4.3.6) ответа не
      ждёт; пока VDM вне скоупа, лишний NAK партнёру не мешает.
- [ ] 🟢 **Back-off Hard Reset после сброса порта источником.** Если detach
      случился в SnkWaitForCaps без единого кадра от источника, на следующих
      аттачах в окне ~10 с не слать Hard Reset по SinkWaitCapTimer, а сразу
      жить по Rp (type-c only); сброс по контракту. Контекст: Ugreen с двумя
      занятыми портами держит наш порт на 5 В / Rp 1.5 А без PD и
      передёргивает его каждые 3 с (1.63 с VBUS, 1.39 с без), пока второй
      порт занят; наши Hard Reset на цикл не влияют (проверено анализатором,
      с ними и без них одинаково), так что это только чтобы не слать
      бессмысленные Hard Reset в источник, который и так в беде. Проблему
      не решает — её с нашей стороны не решает ничто.
- [ ] 🟢 **GET_PDOS партнёра** отдаёт только кэш sink-стороны.
      Sink_Capabilities партнёра, когда мы source, не кэшируются; поля Type и
      Range игнорируются (`ucsi_ppm_cmd.c`, «partner PDOs aren't tracked
      yet»). Linux-драйвер шлёт GET_PDOS только при `PDO Details` в
      bmOptionalFeatures, у нас бит снят, так что сейчас команду никто не
      вызывает.
- [ ] 🟢 **Завершение SET_PDR / SET_UOR / SET_POWER_LEVEL по результату.**
      UCSI 3.0 §6.5.9–6.5.10: «if the swap fails for any reason, the command
      returns an error». Мы завершаем команду в момент отправки (или
      парковки) AMS. Linux-драйвер ucsi на CCI команды не смотрит вовсе:
      `ucsi_pr_swap`/`ucsi_dr_swap` ждут Connector Change со сменой роли до
      5 с (`UCSI_SWAP_TIMEOUT_MS`) и на Reject партнёра возвращают -ETIMEDOUT.
      Итог для хоста верный, только медленный, поэтому не для v1. Честное
      решение — асинхронное завершение (Busy → Command Completed с Error),
      `cmd_state` под это заложен; тогда драйвер получит ошибку сразу из
      `ucsi_role_cmd`.

## 3. Type-C 🟡

- [ ] 🟢 **Try.SRC / Try.SNK** ([`type-c-sm.md`](type-c-sm.md) §10.1) — выбор
      предпочтительной роли при встрече с другим DRP (ноутбук, DRP-зарядка).
      Для карманного устройства логичнее Try.SNK. Прежний симптом «ложный SRC
      и дёрганье OTG без партнёра» к этому отношения не имел и закрыт:
      проверка BC_LVL при коммите SRC не пускает OTG, а TOG_RD_ONLY=1 убрал
      петлю на Ra пустого e-marked кабеля.
- [ ] **Debug Accessory** принимается как обычный sink (§10.3). Осознанно, но
      проверить на реальном debug-кабеле хотя бы раз.

## 4. Что сознательно не делаем в v1

Чтобы не возвращаться к этому в обсуждениях:

- Chunking extended-сообщений (нечего слать длиннее 26 байт).
- VDM / Alt Mode / Discover Identity (структурные VDM — NAK; GET_CURRENT_CAM
  отвечает «ни в одном», настоящая реализация — вторая стадия).
- SOP'/SOP'' и VCONN (не источаем).
- PPS / APDO, EPR, FR_Swap, BIST.
- tSrcHoldsBus (§7.31.13.2) — необязательная оптимизация Rp.
