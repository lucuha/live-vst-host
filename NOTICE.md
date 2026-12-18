# Live Guitar Host licensing and third-party notices

Host source code copyright (C) 2026 lucuha. The project-owned source is available under the GNU Affero General Public License, version 3 only (`AGPL-3.0-only`); see [LICENSE](LICENSE). The program is provided without warranty. The following third-party components retain their own license and copyright notices.

| Component | Terms for this combination | Source |
| --- | --- | --- |
| JUCE Framework modules | AGPL-3.0; Raw Material Software Limited and contributors | [JUCE revision e929d107](https://github.com/juce-framework/JUCE/tree/e929d107f59a7d14d826236bbe66fcc4ee46fdc8) |
| Free Studio Technologies (FST) 0.177.0 compatibility headers | GPL version 3 is used for this combination. The original headers remain GPL-3.0-or-later; IOhannes m zmolnig, IEM. | [Included headers, modifications and license](third_party/fst/README.md) |
| ASIO interfaces bundled in JUCE | GPL version 3 option, Steinberg Media Technologies GmbH | [Pinned JUCE ASIO interface files and separate license](https://github.com/juce-framework/JUCE/tree/e929d107f59a7d14d826236bbe66fcc4ee46fdc8/modules/juce_audio_devices/native/asio) |
| VST3 SDK portions bundled in JUCE | MIT, Steinberg Media Technologies GmbH and contributors | [Pinned JUCE VST3 SDK notices](https://github.com/juce-framework/JUCE/tree/e929d107f59a7d14d826236bbe66fcc4ee46fdc8/modules/juce_audio_processors_headless/format_types/VST3_SDK) |

Section 13 of GPLv3 and AGPLv3 allows this combination; the components retain their applicable notices. The Windows distribution includes license copies and identified corresponding source. The `Source` archive for a published version sits beside the Windows ZIP on its [release page](https://github.com/lucuha/live-vst-host/releases).

The proprietary Steinberg VST2 SDK is not used. No third-party effect, device driver, or Microsoft runtime installer is distributed with the Windows ZIP.

VST and ASIO are trademarks of Steinberg Media Technologies GmbH. References to those standards describe interoperability. Live Guitar Host is not a Steinberg product and uses no Steinberg logos.
