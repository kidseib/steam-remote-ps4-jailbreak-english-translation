# SteamLink PS4

Cliente **Steam Remote Play** (homebrew) para **PS4 com GoldHEN**, escrito em
C++17 sobre OpenOrbis. Instala como `.pkg`, faz pareamento por PIN com o PC e
transmite o jogo em **1920x1080 a 60 fps** com **decodificação de vídeo por
hardware**, **áudio PCM 48 kHz estéreo** e **DualShock 4** por Remote HID.

Versão atual: **1.0.35**.

## Requisitos

- PS4 (Slim, Fat ou Pro) com **GoldHEN** habilitado.
- PC com **Steam** e **Remote Play** ligado (Steam → Configurações → Remote
  Play → *Ativar Remote Play*), na mesma rede local do console.
- Um DualShock 4 conectado ao PS4.

## Instalação

1. Baixe `SteamLinkPs4_1.0.35.pkg` na página de Releases.
2. Instale o pacote pelo instalador de PKG do GoldHEN.
3. Abra **Steam Link PS4** no menu do console.

O PC aparece automaticamente na tela inicial. Se houver mais de um PC com Steam
na rede, use **Quadrado** para alternar e **X** para escolher.

## Primeiro uso (pareamento)

1. Na tela inicial, selecione o PC e confirme.
2. O PC mostra um **PIN de 4 dígitos**.
3. Digite o PIN no console com o DualShock e confirme.

O pareamento é feito uma única vez por PC. Depois disso a transmissão inicia
direto. Se o PC trocar de endereço na rede, o cliente continua encontrando-o
pelo nome.

## Controles

| Ação | Botão |
| --- | --- |
| Navegar | Direcional / analógico esquerdo |
| Selecionar | **X** |
| Voltar | **Círculo** |
| Procurar o PC novamente | **Triângulo** |
| Abrir Configurações | **Options** |
| Trocar o PC selecionado | **Quadrado** |
| Menu do console | **PS** |

Durante a transmissão o controle pertence ao jogo. Para abrir o menu local do
cliente:

- **Toque no touchpad**: abre o overlay com *Voltar ao Steam*, *Encerrar
  transmissão* e *Continuar*.
- **Options + touchpad por ~1 segundo**: encerra a transmissão de emergência.
- **Fechar o aplicativo pelo menu do PS4** encerra tudo de forma ordenada
  (threads, áudio, vídeo e rede são liberados antes da saída).

## Recursos

- Descoberta automática de PCs com Steam na rede local (UDP 27036).
- Pareamento por PIN com escrow RSA-2048 e troca de chaves X25519.
- Vídeo H.264 1080p60 decodificado por hardware (`sceVideodec2`), sem
  reescalonamento.
- Áudio **Raw PCM 48 kHz estéreo** (`sceAudioOut`), com buffer de ~21 ms para
  manter o som sincronizado com a imagem.
- Interface no estilo Steam Link: home, computadores, pareamento, presets,
  configurações, avançado, tela de conexão e overlay durante o jogo.
- Retorno automático à tela inicial quando o PC encerra a transmissão, com nova
  busca de PCs.
- Áudio pode ser ligado/desligado em **Configurações** (a escolha é mantida
  entre as execuções).

## Limites conhecidos

- Resolução máxima 1920x1080 a 60 fps.
- Áudio sem compressão (PCM); codecs com perda não são usados.
- Requer o PC com Remote Play ativo e o console pareado.
- O aplicativo é de uso pessoal/educacional, sem vínculo com a Valve ou a Sony.

## Diagnóstico

O cliente grava arquivos em `/data` no PS4. Para reportar um problema, envie:

- `/data/steamlink-ui.log` — inicialização, sessão, áudio, encerramento;
- `/data/steamlink-discovery.log` — descoberta e pareamento.

Para conferir uma execução de áudio:

```sh
node tools/audio-log-check.mjs /caminho/steamlink-ui.log
```

O verificador aponta, passo a passo, a negociação do codec, a abertura do
`sceAudioOut`, o pré-buffer, o fluxo contínuo e o encerramento.

## Compilar

### Requisitos

- Node.js 22+
- [OpenOrbis PS4 Toolchain](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain)
- LLVM Clang 18 e LLD 18
- Zig (apenas para as ferramentas de PC)

### Testes e ferramentas de PC

```powershell
npm install
npm run build
npm test
```

### Pacote do PS4

```powershell
$env:OO_PS4_TOOLCHAIN = 'C:\caminho\OpenOrbis\PS4Toolchain'
$env:CLANG = 'C:\caminho\LLVM\bin\clang.exe'
$env:LLD = 'C:\caminho\LLVM\bin\ld.lld.exe'
npm run package:ps4
npm run verify:ps4
```

`npm run verify:ps4` valida assinaturas e layout do PKG, compara byte a byte os
módulos e assets extraídos e confirma o ícone. O resultado fica em
`ps4/build/v1.0.35/video/`.

Em Linux/WSL, a receita equivalente usa `make -C ps4 pkg` e `make -C ps4 verify`.

### Nomes dos arquivos

O PKG interno mantém o **Content ID** exigido pelo PS4
(`IV0000-STLQ00001_00-STEAMLINKPROBE00`), o que permite atualizar por cima da
instalação existente. O arquivo publicado na release usa o nome do projeto e a
versão: `SteamLinkPs4_1.0.35.pkg` (cópia byte a byte do PKG validado).

## Estrutura do repositório

```text
include/steamlink/   protocolo, sessão de mídia, UI e áudio (portável)
src/                 descoberta, pareamento, criptografia, UI e CLI de PC
ps4/                 cliente para PS4: VideoOut, áudio, decoder, pads e descoberta
tests/               testes de host (protocolo, UI, mídia, áudio, criptografia)
scripts/             build, empacotamento e verificação do PKG
tools/               verificador de log de áudio e preview da interface
```

## Licença

MIT. Consulte `LICENSE`.
