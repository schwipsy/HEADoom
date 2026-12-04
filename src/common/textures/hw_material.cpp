/*
** hw_material.cpp
**
**
**
**---------------------------------------------------------------------------
**
** Copyright 2004-2016 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

#include "filesystem.h"
#include "m_png.h"
#include "c_dispatch.h"
#include "hw_ihwtexture.h"
#include "hw_material.h"
#include "texturemanager.h"
#include "c_cvars.h"
#include "v_video.h"
#include "parallel_for.h"
#include <cmath>
#include <vector>


CVAR(Bool, gl_customshader, true, 0);
EXTERN_CVAR(Int, gl_texture_reduce)


static IHardwareTexture* (*layercallback)(int layer, int translation);
TArray<UserShaderDesc> usershaders;

void FMaterial::SetLayerCallback(IHardwareTexture* (*cb)(int layer, int translation))
{
	layercallback = cb;
}

//===========================================================================
//
// Constructor
//
//===========================================================================

static void FlushAutoNormals()
{
	// Clear descriptors before dropping images. Materials remain valid for render-state caches.
	for (int i = 0; i < TexMan.NumTextures(); ++i)
	{
		auto tex = TexMan.GameByIndex(i);
		for (int slot = 17; slot < 33; ++slot)
		{
			auto material = tex->GetMaterial(slot);
			if (material && material->GetGeneratedNormal())
			{
				material->DeleteDescriptors();
				material->GetGeneratedNormal()->CleanHardwareTextures();
			}
		}
	}
}

constexpr int AutoNormalConfig = CVAR_ARCHIVE | CVAR_GLOBALCONFIG | CVAR_NOINITCALL;
CUSTOM_CVAR(Bool, hc_autonormal, true, AutoNormalConfig) { FlushAutoNormals(); }
CUSTOM_CVAR(Float, hc_autonormal_strength, 3.5f, AutoNormalConfig) { FlushAutoNormals(); }
CUSTOM_CVAR(Int, hc_autonormal_blur, 1, AutoNormalConfig) { FlushAutoNormals(); }
CUSTOM_CVAR(Bool, hc_autonormal_invert, false, AutoNormalConfig) { FlushAutoNormals(); }
CUSTOM_CVAR(Float, hc_autonormal_contrast, 1.3f, AutoNormalConfig) { FlushAutoNormals(); }
CUSTOM_CVAR(Float, hc_autonormal_detail, 0.65f, AutoNormalConfig) { FlushAutoNormals(); }
CUSTOM_CVAR(Int, hc_autonormal_scale, 1, AutoNormalConfig) { FlushAutoNormals(); }
CUSTOM_CVAR(Bool, hc_autonormal_flats, true, AutoNormalConfig) { FlushAutoNormals(); }
CUSTOM_CVAR(Bool, hc_autonormal_models, true, AutoNormalConfig) { FlushAutoNormals(); }
CUSTOM_CVAR(Int, hc_autonormal_minsize, 32, AutoNormalConfig) { FlushAutoNormals(); }
CVAR(Float, hc_autonormal_specular, 2.f, AutoNormalConfig)
CUSTOM_CVAR(Float, hc_autonormal_dist, 1500.f, AutoNormalConfig) { FlushAutoNormals(); }

class FAutoNormalTexture final : public FTexture
{
	FTexture* const Source;
	const int UploadFlags;

public:
	FAutoNormalTexture(FTexture* source, int flags) : Source(source), UploadFlags(flags)
	{
		CopySize(source);
	}

	FTextureBuffer CreateTexBuffer(int, int flags) override
	{
		auto base = Source->CreateTexBuffer(0, UploadFlags | CTF_ProcessData | (flags & CTF_CheckOnly));
		FTextureBuffer result;
		const int w = result.mWidth = base.mWidth;
		const int h = result.mHeight = base.mHeight;
		if (flags & CTF_CheckOnly) return result;

		const int radius = clamp<int>(hc_autonormal_blur, 0, 4);
		const int step = clamp<int>(hc_autonormal_scale, 1, 4);
		const float contrast = clamp<float>(hc_autonormal_contrast, 0.f, 4.f);
		const float fine = clamp<float>(hc_autonormal_detail, 0.f, 1.f);
		const float strength = clamp<float>(hc_autonormal_strength, 0.f, 10.f) * (hc_autonormal_invert ? -1.f : 1.f);
		const size_t count = size_t(w) * h;
		std::vector<float> height(count);
		auto rows = [w, h](auto fn)
		{
			constexpr int batch = 16;
			auto run = [h, &fn](int first)
			{
				for (int y = first; y < min(first + batch, h); ++y) fn(y);
			};
			if (size_t(w) * h >= 256 * 256)
				parallel_for((h + batch - 1) / batch, [&](int i) { run(i * batch); });
			else
				for (int y = 0; y < h; y += batch) run(y);
		};
		rows([&](int y)
		{
			for (int x = 0; x < w; ++x)
			{
				const size_t i = size_t(y) * w + x;
				const auto p = base.mBuffer + i * 4;
				const float luma = (0.2126f * p[2] + 0.7152f * p[1] + 0.0722f * p[0]) / 255.f;
				height[i] = clamp((luma - 0.5f) * contrast + 0.5f, 0.f, 1.f);
			}
		});

		// Tile both axes like the source material, including across the filter footprint.
		auto wrap = [](int pos, int extent) { return (pos % extent + extent) % extent; };
		if (radius)
		{
			std::vector<float> horizontal(count);
			const float weight = 1.f / (radius * 2 + 1);
			rows([&](int y)
			{
				const size_t row = size_t(y) * w;
				for (int x = 0; x < w; ++x)
				{
					float sum = 0;
					for (int dx = -radius; dx <= radius; ++dx) sum += height[row + wrap(x + dx, w)];
					horizontal[row + x] = sum * weight;
				}
			});
			rows([&](int y)
			{
				for (int x = 0; x < w; ++x)
				{
					float sum = 0;
					for (int dy = -radius; dy <= radius; ++dy) sum += horizontal[size_t(wrap(y + dy, h)) * w + x];
					height[size_t(y) * w + x] = sum * weight;
				}
			});
		}

		result.mBuffer = new uint8_t[count * 4];
		auto encode = [](float n) { return uint8_t(std::lround(128.f + 127.f * n)); };
		rows([&](int y)
		{
			for (int x = 0; x < w; ++x)
			{
				auto sample = [&](int dx, int dy) { return height[size_t(wrap(y + dy, h)) * w + wrap(x + dx, w)]; };
				const int coarse = step * 2;
				const float dx = fine * (sample(step, 0) - sample(-step, 0)) +
					(1.f - fine) * (sample(coarse, 0) - sample(-coarse, 0)) * 0.5f;
				const float dy = fine * (sample(0, step) - sample(0, -step)) +
					(1.f - fine) * (sample(0, coarse) - sample(0, -coarse)) * 0.5f;
				const float nx = -dx * strength / step;
				const float ny = dy * strength / step; // Green-up normal convention.
				const float nz = 1.f / std::sqrt(1.f + nx * nx + ny * ny);
				const size_t i = size_t(y) * w + x;
				auto pixel = result.mBuffer + i * 4;
				pixel[0] = encode(nz);
				pixel[1] = encode(ny * nz);
				pixel[2] = encode(nx * nz);
				pixel[3] = uint8_t(std::lround(255.f * height[i]));
			}
		});
		return result;
	}
};

static int MaterialIndex(int flags)
{
	if (flags & CTF_Indexed) return 16;
	return ((flags & CTF_CreateMask) | ((flags & CTF_ScaleMask) >> 3)) + ((flags & CTF_AutoNormal) ? 17 : 0);
}

FMaterial::FMaterial(FGameTexture * tx, int scaleflags)
{
	mShaderIndex = SHADER_Default;
	sourcetex = tx;
	auto imgtex = tx->GetTexture();
	const int uploadFlags = scaleflags & ~CTF_AutoNormal;
	mTextureLayers.Push({ imgtex, uploadFlags });

	if (tx->GetUseType() == ETextureType::SWCanvas && static_cast<FWrapperTexture*>(imgtex)->GetColorFormat() == 0)
	{
		mShaderIndex = SHADER_Paletted;
	}
	else if (scaleflags & CTF_Indexed)
	{
		mTextureLayers[0].scaleFlags |= CTF_Indexed;
		mShaderIndex = SHADER_Paletted;
	}
	else if (tx->isHardwareCanvas())
	{
		if (tx->GetShaderIndex() >= FIRST_USER_SHADER)
		{
			mShaderIndex = tx->GetShaderIndex();
		}
		// no additional layers for cameratexture
	}
	else
	{
		if (tx->isWarped())
		{
			mShaderIndex = tx->isWarped(); // This picks SHADER_Warp1 or SHADER_Warp2
		}
		// Note that the material takes no ownership of the texture!
		else if (tx->Layers && tx->Layers->Normal.get() && tx->Layers->Specular.get())
		{
			for (auto &texture : { tx->Layers->Normal.get(), tx->Layers->Specular.get() })
			{
				mTextureLayers.Push({ texture, scaleflags & CTF_ScaleMask });
			}
			mShaderIndex = SHADER_Specular;
		}
		else if (tx->Layers && tx->Layers->Normal.get() && tx->Layers->Metallic.get() && tx->Layers->Roughness.get() && tx->Layers->AmbientOcclusion.get())
		{
			for (auto &texture : { tx->Layers->Normal.get(), tx->Layers->Metallic.get(), tx->Layers->Roughness.get(), tx->Layers->AmbientOcclusion.get() })
			{
				mTextureLayers.Push({ texture, scaleflags & CTF_ScaleMask });
			}
			mShaderIndex = SHADER_PBR;
		}

		// Note that these layers must present a valid texture even if not used, because empty TMUs in the shader are an undefined condition.
		tx->CreateDefaultBrightmap();
		auto placeholder = TexMan.GameByIndex(1);
		if (tx->Brightmap.get())
		{
			mTextureLayers.Push({ tx->Brightmap.get(), uploadFlags });
			mLayerFlags |= TEXF_Brightmap;
		}
		else
		{
			mTextureLayers.Push({ placeholder->GetTexture(), 0 });
		}
		if (tx->Layers && tx->Layers->Detailmap.get())
		{
			mTextureLayers.Push({ tx->Layers->Detailmap.get(), scaleflags & CTF_ScaleMask });
			mLayerFlags |= TEXF_Detailmap;
		}
		else
		{
			mTextureLayers.Push({ placeholder->GetTexture(), 0 });
		}
		if (tx->Layers && tx->Layers->Glowmap.get())
		{
			mTextureLayers.Push({ tx->Layers->Glowmap.get(), uploadFlags });
			mLayerFlags |= TEXF_Glowmap;
		}
		else
		{
			mTextureLayers.Push({ placeholder->GetTexture(), 0 });
		}

		if (scaleflags & CTF_AutoNormal)
		{
			mGeneratedNormal = new FAutoNormalTexture(imgtex, uploadFlags);
			mTextureLayers.Push({ mGeneratedNormal.get(), 0 });
			mShaderIndex = SHADER_AutoNormal;
		}

		auto index = tx->GetShaderIndex();
		if (gl_customshader)
		{
			if (index >= FIRST_USER_SHADER)
			{
				const UserShaderDesc& usershader = usershaders[index - FIRST_USER_SHADER];
				if (usershader.shaderType == mShaderIndex) // Only apply user shader if it matches the expected material
				{
					if (tx->Layers)
					{
						for (auto& texture : tx->Layers->CustomShaderTextures)
						{
							if (texture == nullptr) continue;
							mTextureLayers.Push({ texture.get(), 0 });	// scalability should be user-definable.
						}
					}
					mShaderIndex = index;
				}
			}
		}
	}
	mScaleFlags = uploadFlags;

	mTextureLayers.ShrinkToFit();
	tx->Material[MaterialIndex(scaleflags)] = this;
}

//===========================================================================
//
// Destructor
//
//===========================================================================

FMaterial::~FMaterial()
{
}


//===========================================================================
//
//
//
//===========================================================================

IHardwareTexture* FMaterial::GetLayer(int i, int translation, MaterialLayerInfo** pLayer) const
{
	if ((mScaleFlags & CTF_Indexed) && i > 0 && layercallback)
	{
		static MaterialLayerInfo deflayer = { nullptr, 0 };
		if (i == 1 || i == 2)
		{
			if (pLayer) *pLayer = &deflayer;
			//This must be done with a user supplied callback because we cannot set up the rules for palette data selection here
			return layercallback(i, translation);
		}
	}
	else
	{
		auto& layer = mTextureLayers[i];
		if (pLayer) *pLayer = &layer;
		if (mScaleFlags & CTF_Indexed) translation = -1;
		if (layer.layerTexture) return layer.layerTexture->GetHardwareTexture(translation, layer.scaleFlags);
	}
	return nullptr;
}

//==========================================================================
//
// Gets a texture from the texture manager and checks its validity for
// GL rendering.
//
//==========================================================================

FMaterial * FMaterial::ValidateTexture(FGameTexture * gtex, int scaleflags, bool create)
{
	if (gtex && gtex->isValid())
	{
		if (scaleflags & CTF_Indexed) scaleflags = CTF_Indexed;
		const int use = scaleflags & CTF_ScaleMask;
		// Reuse the ordinary material at 100%, unless the weapon path needs
		// to bypass legacy reduction.
		if (use && (!gtex->GetTexture()->GetImage() ||
			(TextureUploadScale(use) == 100 && (use != CTF_WeaponScale || gl_texture_reduce == 0))))
		{
			scaleflags &= ~CTF_ScaleMask;
		}
		if (!gtex->expandSprites()) scaleflags &= ~CTF_Expand;

		const auto img = gtex->GetTexture();
		if ((scaleflags & CTF_AutoNormal) &&
			(!hc_autonormal || screen->Backend() == 0 || !img->GetImage() || img->isCanvas() ||
			 gtex->isWarped() || gtex->GetNormalmap() || gtex->GetShaderIndex() >= FIRST_USER_SHADER ||
			 img->GetWidth() < max(1, *hc_autonormal_minsize) || img->GetHeight() < max(1, *hc_autonormal_minsize)))
		{
			scaleflags &= ~CTF_AutoNormal;
		}

		FMaterial *hwtex = gtex->Material[MaterialIndex(scaleflags)];
		if (hwtex == NULL && create)
		{
			hwtex = screen->CreateMaterial(gtex, scaleflags);
		}
		return hwtex;
	}
	return NULL;
}

void DeleteMaterial(FMaterial* mat)
{
	delete mat;
}
