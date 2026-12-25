<h1 align="center">iDroid pour HarmonyOS NEXT</h1>

<p align="center">
  <a href="README.md">English</a> · <b>Français</b> · <a href="README.zh-CN.md">简体中文</a>
</p>

<p align="center">
  Un portage non officiel d'<a href="https://github.com/tiann/iDroid">iDroid</a> sur HarmonyOS NEXT :<br>
  iOS non modifié tourne nativement sur un téléphone Huawei, dans une application ordinaire.<br>
  Sans flash. Sans root. Sans émulation du processeur.
</p>

<p align="center">
  <a href="#état-actuel">État actuel</a> ·
  <a href="#ce-qui-a-été-fait">Ce qui a été fait</a> ·
  <a href="#feuille-de-route">Feuille de route</a> ·
  <a href="#compilation">Compilation</a> ·
  <a href="https://github.com/tiann/iDroid">iDroid d'origine</a> ·
  <a href="KNOWN-ISSUES.md">Problèmes connus</a>
</p>

---

> Ce texte est une traduction du [README anglais](README.md), qui fait foi en cas de différence.
> Les documents vers lesquels il renvoie sont en anglais.

Ce dépôt est un **fork de [tiann/iDroid](https://github.com/tiann/iDroid)**. iDroid exécute
l'espace utilisateur d'un firmware iOS non modifié (iOS 27.2.1 / 24B156, `iPhone14,7`) sur Android
arm64, sans émulation du processeur ni hyperviseur : un petit programme, `ikernel`, remplace le
noyau XNU d'Apple et répond aux appels système, aux IPC Mach et aux requêtes IOKit des processus
iOS, qui s'exécutent comme des processus Linux ordinaires. Les idées, `ikernel`, `fwprep` et la
pile graphique sont l'œuvre des auteurs du projet d'origine ; ce fork ajoute ce qu'il faut pour les
faire fonctionner sur **HarmonyOS NEXT**.

> **Travail en cours, au stade de la recherche.** Sur un seul appareil de test, iOS démarre jusqu'à
> l'écran d'accueil, en général en moins d'une minute, l'affichage passe par le GPU du téléphone, et
> Réglages, Notes, Horloge et Photos s'ouvrent. Les autres applications n'ont pas été testées ou ne
> fonctionnent pas encore. N'espérez pas un téléphone utilisable au quotidien.
> Ce dépôt ne contient aucun logiciel d'Apple : l'application télécharge le firmware sur votre
> appareil directement depuis les serveurs d'Apple.

## Pourquoi HarmonyOS NEXT est une cible différente

HarmonyOS NEXT n'a pas d'environnement d'exécution Android qui lui soit propre. Les applications
Android tournent dans un conteneur de compatibilité (DroiTong, aussi appelé AnCo, `anco_hmos`), qui
ressemble à Android 16 sans en être un. Sur l'appareil de test, il diffère d'un téléphone Android
sur des points qui contredisent les hypothèses de l'iDroid d'origine :

| Domaine | Ce que fait le conteneur | Ce que ce fork y change |
| --- | --- | --- |
| **Limite de processus** | La limite de processus fantômes d'Android (32) est appliquée et ne peut pas être levée : il n'y a ni page d'options pour les développeurs ni ADB. `launchd` reçoit un SIGKILL dès que l'application a environ 31 processus vivants, alors qu'iOS en veut 60 ou plus. | Un budget de processus, avec admission à la demande et délestage par niveaux (29 processus hôtes). Par-dessus, le **swap de processus** : les processus iOS inactifs sont figés et sauvegardés, et leur processus hôte se termine ; iOS voit ainsi tous ses processus sans que l'hôte en voie jamais plus que la limite. |
| **Espace d'adressage** | Adresses virtuelles utilisateur sur 39 bits. Le noyau place `[vdso]` et `brk` dans la plage que le projet d'origine réserve aux invités, et répond `EFAULT` au lieu d'`EEXIST` quand un mappage fixe entre en collision avec elle. | `ikernel` est lié à 256 Gio, les `mmap` de grandes régions anonymes sont redirigés vers 336–448 Gio avec nouvelles tentatives, et les trous de l'hôte dans la fenêtre des invités sont évités. |
| **Interception des appels système** | La politique seccomp du conteneur refuse `SECCOMP_RET_TRAP`. | Les instructions `svc #0x80` des invités sont réécrites au chargement en un `UDF`, qui passe par `SIGILL` pour arriver au même répartiteur. |
| **Authentification des pointeurs** | Le Kirin 9020 a `FEAT_FPAC` sans `FEAT_FPACCOMBINE`, et les clés PAC ne peuvent pas être désactivées. Les instructions `AUT*` qui échouent provoquent une exception, et `BLRAA`/`RETAA` sur des pointeurs non signés corrompent le PC. | `fwprep` remplace par des `NOP` les instructions PAC de l'espace HINT, `ikernel` émule les autres sur `SIGILL`, et les lectures d'instructions à une adresse corrompue sont récupérées pour les binaires laissés intacts (`libcorecrypto`, pour que les autotests FIPS réussissent). |
| **Fileports Mach** | `recvmsg(MSG_PEEK)` perd les descripteurs de fichiers `SCM_RIGHTS`. | Le descripteur est reçu puis remis en file de façon atomique, au lieu d'être seulement consulté. |
| **GPU** | Le Maleoon 920 propose Vulkan 1.3 mais pas `shaderInt64`, dont `metal2vulkan` a besoin, et n'a pas de pilote Mesa. | L'adaptateur Vulkan réécrit les entiers 64 bits de chaque shader en paires d'entiers 32 bits, et l'application dessine les images du GPU dans sa propre vue, car le conteneur n'affiche aucune couche `ASurfaceControl`. Un paquet compilé sans la partie GPU dessine avec le processeur. |
| **Limitation des surfaces** | Les redessins à 90 Hz de l'écran de démarrage saturaient le compositeur du conteneur et figeaient l'interface. | L'écran de démarrage se met à jour à 1 Hz, avec une télémétrie en direct et un bouton **Share logs**. |

Chacune de ces solutions de repli est activée par une détection des capacités au démarrage
(`ikernel --check-caps`, `ikernel --probe-host`) : un téléphone sous Android ordinaire suit donc le
même chemin rapide que le projet d'origine.

Les détails, fichier par fichier : [docs/harmonyos-droitong.md](docs/harmonyos-droitong.md).

## État actuel

Appareil de test : **Huawei Pura X (`VDE-AL10`)**, Kirin 9020, 16 Go de RAM, HarmonyOS 7.0.0.111,
DroiTong avec Android 16 / API 36, Linux 6.6.98. État au 25 décembre 2026 (version de test 671).

| | |
| --- | --- |
| Contrôle de l'appareil, téléchargement et préparation du firmware | Fonctionne. 10,8 Go de firmware préparés, volume Data formaté. |
| `launchd` et le socle d'iOS 27.2.1 | Démarre. Les autotests FIPS, `SpringBoard`, `backboardd`, `installd`, `securityd` et les autres démarrent sans plantage d'iOS. |
| Affichage, tactile, son, volume | Fonctionnent : le vrai logo de démarrage d'iOS et l'écran d'accueil sur l'écran du téléphone. |
| Écran d'accueil | **Fonctionne.** Ses icônes apparaissent environ 35 à 60 s après le lancement. Il fallait de 2 à 3 minutes et demie le 22 décembre 2026. |
| Ouverture des applications | **Réglages, Notes, Horloge et Photos s'ouvrent** : 16 lancements sur 16 en 4 démarrages. Calendrier, Safari, les autres applications intégrées et les applications tierces n'ont pas été vraiment testés. |
| Horloge | Les minuteurs et les alarmes affichent leur alerte et sonnent, en général avec 3 à 15 s de retard. |
| Recherche | S'ouvre d'un glissement vers le bas, même après l'utilisation d'applications (7 essais sur 8). |
| Clavier | Fonctionne dans le champ de recherche de Réglages, même après la sonnerie d'un minuteur (7 sur 7). Les autres applications n'ont pas été testées. |
| Graphismes matériels | Fonctionnent sur le Maleoon 920 : tout l'écran d'iOS, 51 à 56 images par seconde en faisant défiler Réglages, souvent moins de 20 pendant l'ouverture d'une application. |
| Bluetooth | Retiré : le conteneur ne donne à iOS aucune puce Bluetooth. Son interrupteur est grisé dans Réglages. |
| Autres appareils HarmonyOS | Non testés. |

Problèmes connus sur ce téléphone :

- Une application ouverte pendant qu'un minuteur sonne n'a souvent pas de clavier, ou ne s'ouvre pas.
- Notes peut mettre plus de 12 s à apparaître juste après une saisie dans une autre application.
- Certains démarrages sont plus lents que d'autres, car iOS attend des services qui n'ont pas encore de place parmi les processus.
- Les widgets Météo et Calendrier restent vides, et certains boutons de Photos étaient mal dessinés lors de la dernière vérification.

## Ce qui a été fait

**1. Mesurer l'hôte au lieu de le supposer.** Cinq séries de sondes sur l'appareil
(`kernel/compat/host_probe.cpp`) ont établi l'organisation des adresses virtuelles et le
comportement de seccomp, de PAC, des fileports et de la création de processus décrits plus haut.
Chaque contournement dépend de leur résultat.

**2. Une version démarrable pour HarmonyOS.** `libikernel.so`, `libfwprep.so`, l'hôte GPU et les
démons côté iOS (son, relais DNS, installateur, localisation) se compilent en un seul APK signé,
hors ligne, en une dizaine de secondes
([docs/harmonyos-build-guide.md](docs/harmonyos-build-guide.md)). L'application indique honnêtement
les limites du conteneur dans son guide d'installation (un mode « contraint », en orange) et ajoute
une sonde de compatibilité de l'hôte et **Share logs**.

**3. Faire démarrer iOS sur ce processeur.** Gestion de PAC pour `FEAT_FPAC` sans
`FEAT_FPACCOMBINE`, interception des appels système sans seccomp, adresse de base haute pour
l'édition de liens et solution de repli pour les fileports (voir le tableau plus haut). Avec cela,
`newfs_apfs` formate le volume Data, et `launchd`, `Obliterator`, `MSUEarlyBootTask` et `FIPS_POST`
réussissent.

**4. Corriger des bogues de concurrence du projet d'origine, révélés par le démarrage plus lent.**
Dans la libc statique de Bionic, `fork()` ne verrouillait pas le `sglue_mutex` de `stdio` : environ
10 % des processus `xpcproxy` créés se bloquaient dans `sysconf(_SC_NPROCESSORS_CONF)`. On est
passé de 57 processus bloqués à 0 en mémorisant le nombre de processeurs avant le premier fork et
en remplaçant `fopen("/proc/meminfo")` ; un verrou de signature de code est aussi maintenu pendant
`fork()`.

**5. Vivre avec 29 processus.** Un sas qui crée les processus un par un, l'admission à la demande
d'après les ports surveillés par `launchd`, un suivi de l'état « sale » à la manière de XNU (les
démons propres qui se terminent d'eux-mêmes partent en premier), des démons essentiels protégés, et
une liste de tâches `launchd` allégée pour les hôtes contraints (`fwprep job -constrained-procs`).
Ensemble, ils ont permis à `launchd`, auparavant tué en moins de 75 secondes, de rester en vie, et
au téléphone d'atteindre l'écran d'accueil. Ce qui ne tient pas est mis en swap quand c'est possible
(point suivant), et terminé sinon.

**6. Le swap de processus** ([docs/process-swapping-plan.md](docs/process-swapping-plan.md)) :

| Phase | Contenu | État |
| --- | --- | --- |
| 0. Mesurer | Un recensement de ce qu'un swap doit conserver et de ce qui exclut un processus. | Fait. Chaque thread de chaque processus attendait dans un appel qu'on peut relancer, et rien ne bloquait parmi les démons non essentiels : feu vert. |
| 1. Figer et relancer sur place | Arrêter chaque thread à un point sûr et ramener les appels bloqués à leur instruction d'interception. | Fait. 588 gels sur 603 ont réussi sur le téléphone en 2 à 4 ms, sans plantage ; les 15 échecs étaient des attentes synchrones de workloop, corrigées en phase 2. |
| 2. Sérialiser l'état du noyau | Un enregistrement de swap (kqueues, workqueues, psynch, ulock, IOKit, entrées mémoire, sockets, signaux et plus), démonté et reconstruit sur place. | Fait. 353 gels sur 353 reconstruits et vérifiés. |
| 3. Vrai swap | La mémoire dans des memfd, les descripteurs confiés au processus de `launchd`, une sortie silencieuse, une restauration par fork depuis `launchd`. | Fait. Le retour prend 85 à 210 ms ; `distnoted`, `tccd`, `keybagd` et `notifyd` reviennent et continuent de répondre. |
| 4. Déclencheurs et budget | Réveil sur message, signal, minuterie ou données de socket ; le swap comme premier choix du budget, l'éviction en dernier recours. | Fait, et utilisé dans toutes les versions depuis. Corrigés en chemin : un message perdu pendant la mise en swap d'un processus (un minuteur sonnait sans son) et un écran figé par un service en swap. |
| 5. Consolidation | Tests invités et ABI pour les appels relançables ; essais de longue durée. | Presque tout reste à faire. |

**7. Ouvrir des applications.** Les arrêts demandés par le chien de garde de RunningBoard ne sont
pas appliqués (comme sous un débogueur), l'application qu'on ouvre et les services qu'elle attend
sont servis en premier, et un service que l'utilisateur attend revient du swap avant les autres.
Lors d'un des premiers essais, sur cinq applications, seule Horloge s'ouvrait ; désormais Réglages,
Notes, Horloge et Photos s'ouvrent l'une après l'autre.

**8. Un démarrage plus rapide.** Les services gardent leur place jusqu'à ce qu'ils aient répondu à
SpringBoard, le code du cache partagé est parcouru une fois par mise à jour de l'application et non
plus à chaque démarrage, et les services qui ne font que perdre du temps sur ce téléphone, comme
celui du Bluetooth, sont retirés.

**9. iOS sur le Maleoon 920.** Les shaders sont réécrits pour se passer d'entiers 64 bits, deux des
noyaux de calcul de Core Animation s'exécutent comme des passes de rendu, et les passes plein écran
ne sont plus redémarrées en cours de route. Réglages défile à plus de 50 images par seconde : le
processeur en donnait environ 25, et la première version GPU 5. Après deux démarrages de suite qui
n'atteignent pas l'écran d'accueil, iOS revient au rendu par le processeur (pas encore essayé sur un
téléphone).

**10. Minuteurs, Recherche et clavier.** Un minuteur ou une alarme a besoin d'une quinzaine de
programmes, l'un après l'autre, pour afficher son alerte et jouer son son ; des places leur sont
désormais libérées peu avant l'heure, puis rendues une fois la sonnerie terminée. Recherche et le
clavier obtiennent une place quand l'utilisateur les demande.

**11. Un lien de développement** (`scripts/devlink.py`, `DevLink.java`) : journaux, journal en
direct, mises à jour de l'APK, captures d'écran, exercices de swap et commande du bouton d'accueil
par Wi-Fi, pour un téléphone sans ADB.

## Feuille de route

La liste de travail est [docs/harmonyos-roadmap.md](docs/harmonyos-roadmap.md). On y trouve les
objectifs qui marqueront la fin du portage (des applications fiables, de meilleures performances, un
démarrage plus rapide) et une étape pour chacun, avec ce que l'on sait et ce qui reste à faire. La
suite : les problèmes cités plus haut, puis le reste des applications d'Apple et les premières
applications tierces.

## Compilation

La version HarmonyOS est la version Android avec les options pour hôte contraint ; le guide donne
les commandes exactes, les chaînes d'outils hors ligne en cache et l'avertissement sur la clé de
signature (un APK signé autrement impose une désinstallation dans le conteneur, ce qui efface les
10,8 Go de firmware) :

- [docs/harmonyos-build-guide.md](docs/harmonyos-build-guide.md) : `ikernel`, `libfwprep.so` et
  l'APK signé en une dizaine de secondes, hors ligne.
- [docs/building.md](docs/building.md) et [docs/development.md](docs/development.md) : chaînes
  d'outils, tests et options d'`ikernel` (communs avec le projet d'origine).

```sh
scripts/build.sh          # ikernel -> build/android/ikernel
scripts/build-apk.sh      # APK -> build/apk/idroid.apk
scripts/test-guest.sh     # tests invités et hôtes autovérifiés
```

Sur cet hôte, l'application lance d'elle-même `ikernel` avec `--max-procs 27` et `fwprep job
-constrained-procs` quand le guide d'installation détecte le conteneur fermé.

## Documentation

| Document | Contenu |
| --- | --- |
| [docs/harmonyos-droitong.md](docs/harmonyos-droitong.md) | Le portage HarmonyOS : résultats des sondes, matrice de compatibilité, chaque changement par fichier |
| [docs/harmonyos-roadmap.md](docs/harmonyos-roadmap.md) | Objectifs, étapes et liste de travail |
| [docs/harmonyos-progress-log.md](docs/harmonyos-progress-log.md) | Journal chronologique des essais sur l'appareil, causes et corrections |
| [docs/process-swapping-plan.md](docs/process-swapping-plan.md) | Swap de processus : conception, phases et résultats sur le téléphone |
| [docs/harmonyos-build-guide.md](docs/harmonyos-build-guide.md) | Compilations rapides hors ligne |
| [docs/architecture.md](docs/architecture.md) | `ikernel`, l'application, les liens avec l'hôte et l'organisation du dépôt (projet d'origine) |
| [gpu/README.md](gpu/README.md) | Rendu matériel, compilation et tests du GPU (projet d'origine) |
| [KNOWN-ISSUES.md](KNOWN-ISSUES.md) | Problèmes connus, appareils requis, prise en charge des GPU (projet d'origine, Android) |
| [CONTRIBUTING.md](CONTRIBUTING.md) | Règles de licence, signature DCO, politique de salle blanche |

## Projet d'origine

Tout le mérite du projet revient aux [auteurs d'iDroid](https://github.com/tiann/iDroid). Leur
README, leur vidéo de démonstration, leurs versions publiées et leur suivi des problèmes couvrent la
version Android : configuration requise, guide d'installation intégré, exécution dans Docker,
installation de fichiers `.ipa` et Metal accéléré par le matériel sur les GPU pris en charge. Metal
sur Vulkan vient de [reims-vgpu](https://github.com/steelbrain/reims-vgpu) et de `metal2vulkan`.

## Mentions légales

Ce fork est indépendant ; il n'est ni affilié au projet iDroid, à Apple, à Google ou à Huawei, ni
approuvé par eux. iOS et iPhone sont des marques d'Apple Inc. ; Android est une marque de
Google LLC ; HarmonyOS et Huawei sont des marques de Huawei Technologies Co., Ltd.

Ce dépôt ne contient ni firmware ni code d'Apple. `kernel/gen/` contient des noms d'appels système
et de routines MIG tirés des tables de XNU, le noyau à code source ouvert d'Apple ;
`gpu/bundle/compat/` déclare quelques appels et structures tels que ces sources les donnent, et
nomme une classe du framework IOGPU du firmware, pour l'édition de liens. Le firmware est un logiciel
d'Apple, sous la licence d'Apple ; c'est à vous de respecter cette licence.

Le nom « iDroid » et l'image du projet sont réservés par le projet d'origine
([TRADEMARKS.md](TRADEMARKS.md)) ; un fork peut dire qu'il est « un fork d'iDroid » et doit prendre un
nom et une icône à lui avant de publier une version.

## Licence

Copyright (C) 2026 les auteurs d'iDroid (l'auteur de chaque commit, dans l'historique git).

iDroid est un logiciel libre : vous pouvez le redistribuer et le modifier selon les termes de la
licence publique générale GNU publiée par la Free Software Foundation, soit la version 3 de la
licence, soit (à votre choix) toute version ultérieure ([LICENSE](LICENSE)). Il est distribué dans
l'espoir qu'il sera utile, mais SANS AUCUNE GARANTIE, pas même la garantie implicite de QUALITÉ
MARCHANDE ou d'ADÉQUATION À UN USAGE PARTICULIER. Chaque fichier source nomme sa licence sur sa
première ligne (`SPDX-License-Identifier`).

Le travail d'autres personnes, dans le dépôt et dans l'application, reste sous sa propre licence :

- `gpu/patches/` contient des modifications de `reims-vgpu` et de `metal2vulkan`, qui appartiennent
  à leurs auteurs sous la GNU GPL (version 2 ou ultérieure) ou la LGPL (version 3 ou ultérieure) ;
  les patches, et `gpu/bundle/compat/` que la compilation du bundle utilise, portent ces licences
  (`GPL-2.0-or-later OR LGPL-3.0-or-later`). L'application contient ces deux composants, compilés
  depuis leurs sources aux commits fixés par `gpu/sources.lock`, avec ces patches.
- `tools/fwprep/aea/` est de blacktop, sous licence MIT
  ([sa licence](tools/fwprep/aea/LICENSE)).

Les contributions sont sous la licence des fichiers qu'elles modifient, signées selon le Developer
Certificate of Origin : [CONTRIBUTING.md](CONTRIBUTING.md).
