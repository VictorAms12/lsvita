# §73 — transparente: fade quase opaco fora do blend (2026-12-22)

Log §72 sem crash (444 MHz mediana 24,1 FPS, 500 MHz mediana 23,4,
rotas diferentes; `linkInvalidStop=0`). Próxima alteração pedida:
transparente com menos passagem dupla/overdraw, sobre a §72 sem intro.

Mudança única em `CVisibilityPlugins::RenderEntity` (só Vita), no
caminho de distance-fade: entidade com alpha de fade >= 250 (já quase
opaca) sai da passagem transparente com blend e cull-none e desenha
como cutout pelo caminho normal (`RenderOneNonRoad`, alpha-test ref
100, culling do modelo); entidade com alpha <= 2 (invisível, inclusive
negativo além do LOD) não é desenhada. Modelos aditivos ficam no
caminho antigo. Contadores `transpCutout`/`transpSkipped` no `perf4`
identificam o item; se der artefato (objeto sólido demais no fade ou
sumindo), retira só ele, sem rollback total.

Build softfp 2021 Release -O2 OK (warnings de enum pré-existentes;
compat header forçado = rebuild completo). VPK
`gtasa-sa_modern-vita-73-transparente-cutout-sem-intro-banner4.vpk`,
4.188.147 bytes, sha256 `146655de…34f1`; arte banner4 e `param.sfo`
byte a byte iguais aos da §72, só o `eboot.bin` mudou, testzip ok.
§72 (`6b96c59d…5f26`) e §50 (`7b16237f…53cc5f`) preservadas, hashes
conferidos antes/depois.

Teste: instalar por cima, abrir direto no menu sem intro, mesma rota
na cidade conferindo árvores/cercas/objetos em fade sem artefato,
mandar `ux0:data/gtasa-pc/log.txt` inteiro. Esperado
`summary: build 73`, `perf4` com `transpCutout>0` e `transp` do
`perf3` igual ou menor. Rollback §72, depois §50.

No visible change intended beyond fade entities at alpha>=250 drawing
as cutout instead of blended; before/after on device is the test above.
