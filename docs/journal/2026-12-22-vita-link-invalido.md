# §72 — crash no oeste da cidade: link de caminho inválido (2026-12-22)

Log `log_0_vqwm.txt` + dump `psp2core-1797954410` (build §71, Vita real,
720x408, 500 MHz, ~448 s): thread 8, exceção 0x30004 (data abort),
PC `0x8105ca2a` = `CCarCtrl::UpdateCarOnRails+0xbe`, leitura do `DirYb`
do `OldLink` via `FindLinkPointer`. Contexto do Víctor: parte oeste da
cidade, carro explodiu, saiu andando.

Nenhum dos três itens da §71 é o suspeito, pelo `perf4` dos 210 beats:
`resNullLabel=0` e a sessão foi em 720x408 (640x368 nem exercitado);
`opaqueSafe=0`/`opaqueMoved=0` sempre (o sort nunca moveu nada);
`texDeferred` só ~13 TXDs na sessão, sem mecanismo ligando upload
adiado a `pLinks`.

Causa: `IsRegionLoaded(CLinkAddress)` checava `pNodes[região]`, mas uma
região com nós e `NumCarPathLinks=0` deixa `pLinks[região]=NULL` em
`LoadPathFindData`. `StopCarIfNodesAreInvalid` passava e
`FindLinkPointer` dereferenciava `NULL + índice*14`.

Correção sem rollback total, os três itens da §71 mantidos:

1. `IsRegionLoaded(link)` no Vita valida não-vazio, região em faixa,
   `pLinks != NULL` e `índice < NumCarPathLinks`.
2. `UpdateCarOnRails` revalida com `StopCarIfNodesAreInvalid` logo após
   `PickNextNodeAccordingStrategy`, antes das leituras `DirXb/DirYb`.
   O carro espera (`bWaitForValidNodes`) e rejoina a estrada quando os
   nós carregam, em vez de crashar.
3. Contador `VT_LINK_INVALID_STOP` na transição para
   `bWaitForValidNodes`, exposto como `linkInvalidStop` no `perf4`.

Build softfp 2021 Release -O2 OK (warnings de enum pré-existentes).
VPK `gtasa-sa_modern-vita-72-link-invalido-sem-intro-banner4.vpk`,
4.188.797 bytes, sha256 `6b96c59d…5f26`; arte banner4 e `param.sfo`
byte a byte iguais aos da §71, só o `eboot.bin` mudou, testzip ok.
§71 (`c6c439bf…e6c84`) e §50 (`7b16237f…53cc5f`) preservadas.

Teste: instalar por cima, abrir direto no menu sem intro, repetir o
oeste da cidade com carro explodindo e andando, mandar o log inteiro.
Esperado `summary: build 72` e `perf4` com `linkInvalidStop` (pode ser
>0 onde antes crashava), sem crash. Rollback §71, depois §50.

No visible change: correção de crash, sem mudança visual ou de gameplay
além de o carro de tráfego esperar em vez de derrubar o jogo.
