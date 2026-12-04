# Calamity OBS

Plugin do OBS Studio da Calamity Gaming. Ele acrescenta um painel da Calamity ao OBS sem mudar o resto do programa.

## O que tem

| Fase | Funcionalidade | Situação |
| --- | --- | --- |
| 1 | Tela vertical (9:16): ao vivo e gravação ao lado da tela normal | Pronta |
| 2 | Nota da cena + contagem para o intervalo | Pronta |
| 3 | Gravação em várias camadas num arquivo só | Pronta |
| — | Conferência antes de ir ao ar (painel **Calamity Conferência**): confere microfone, vozes do VDO.Ninja, câmera, jogo e som repetido; roda sozinha ao iniciar a transmissão e avisa numa janela; só olha, não muda nada | Em teste |
| 4 | Instalador de dois cliques para a equipe | Planejada |

## Instalar (para testar)

1. Desinstale o **Aitum Stream Suite** e o **Aitum Vertical**, se estiverem instalados. Eles criam a mesma tela vertical e o Calamity OBS não liga junto com eles.
2. Baixe o instalador `calamity-obs-…-windows-x64-Installer.exe` na aba **Actions** (ou em **Releases**, quando houver uma versão publicada).
3. Feche o OBS, rode o instalador e abra o OBS de novo. O painel **Calamity Vertical** aparece no menu **Painéis**.

## Créditos e licença

O Calamity OBS é baseado no [Aitum Vertical](https://github.com/Aitum/obs-vertical-canvas), da [Aitum](https://aitum.tv), e segue a mesma licença: **GPL-2.0** (veja [LICENSE](LICENSE)). O código da Aitum entra neste repositório pelo remoto `aitum`, para trazer as correções deles quando o OBS atualizar:

```
git remote add aitum https://github.com/Aitum/obs-vertical-canvas.git
git fetch aitum
git merge aitum/main
```

## Montagem

O GitHub monta o plugin e o instalador do Windows sozinho a cada envio (`.github/workflows`). Para montar no próprio PC, siga as instruções de compilação de plugins do OBS: `cmake --preset windows-x64` e depois `cmake --build --preset windows-x64`.
