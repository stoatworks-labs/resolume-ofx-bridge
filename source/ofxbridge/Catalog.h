#pragma once
//
// Discovery + introspection: find OFX bundles, run the describe actions, and
// flatten each plugin's parameters into a form the generator can turn into an
// FFGL parameter table.
//
// Describing a plugin means loading and running its code, so this is also where
// we tolerate plugins that crash or refuse to load: a failure is recorded on the
// PluginDesc rather than propagated.
//

#include <memory>
#include <string>
#include <vector>

namespace ofxbridge {

/// One OFX parameter, normalised across the OFX param types.
struct ParamDesc
{
	/// OFX param name. Stable identifier; used for serialisation on both sides.
	std::string name;
	/// Human label as the plugin wants it shown.
	std::string label;
	/// One of the kOfxParamType* strings.
	std::string type;
	/// Name of the enclosing group param, or empty.
	std::string parent;
	std::string hint;

	bool secret  = false;
	bool enabled = true;

	/// Number of components: 1 for Double/Int, 2 for Double2D, 3 for RGB, 4 for RGBA.
	int dimension = 1;

	/// Per-component range and defaults. Ranges are the *display* range where the
	/// plugin gave one, because that is what a UI slider should span; the hard
	/// min/max is kept separately for clamping.
	bool hasDisplayRange = false;
	std::vector< double > displayMin;
	std::vector< double > displayMax;
	std::vector< double > hardMin;
	std::vector< double > hardMax;
	std::vector< double > defaults;

	/// Choice param options, in order.
	std::vector< std::string > choices;
	/// Default for string params.
	std::string stringDefault;
	bool boolDefault = false;
};

/// One plugin inside a bundle (a bundle may export several).
struct PluginDesc
{
	std::string identifier;
	std::string label;
	std::string grouping;
	int versionMajor = 0;
	int versionMinor = 0;

	std::string bundlePath;
	/// Index of this plugin within its bundle's OfxGetPlugin() enumeration.
	int indexInBundle = 0;

	std::vector< std::string > contexts;
	bool supportsFilter = false;

	/// True if the plugin advertises OFX OpenGL render. When it does, and the
	/// host agrees, the wrapper hands over GL textures and no pixel crosses to
	/// the CPU.
	bool supportsOpenGLRender = false;

	/// True if the plugin advertises OFX Metal render. Such plugins are often
	/// GPU-only: without this path they do not render slowly, they fail.
	bool supportsMetalRender = false;

	/// True if the plugin advertises OFX OpenCL *buffer* render.
	bool supportsOpenCLRender = false;

	/// True if the plugin advertises OFX CUDA render.
	///
	/// Detection works everywhere, but the bridge does not: see
	/// docs/04-gpu-acceleration.md. On a machine without CUDA such a plugin is
	/// reported and then declined, rather than half-run.
	bool supportsCudaRender = false;

	std::vector< ParamDesc > params;

	/// Non-empty if describe failed; the plugin is then unusable.
	std::string error;
};

/// The conventional OFX plugin directories for this platform, plus anything on
/// the OFX_PLUGIN_PATH environment variable.
std::vector< std::string > defaultSearchPaths();

/// Scan `searchPaths`, load every bundle found, and describe every plugin.
/// `log` accumulates human-readable progress and any load failures.
std::vector< PluginDesc > scanAndDescribe( const std::vector< std::string >& searchPaths, std::string& log,
										   const std::string& context = "OfxImageEffectContextFilter" );

/// Serialise a described plugin to the JSON manifest a generated wrapper reads
/// at load time.
std::string toManifestJson( const PluginDesc& plugin );

class Host;
class Effect;

/// Load one bundle and create an instance of the plugin with `identifier` in the
/// Filter context.
///
/// Deliberately scoped to a single bundle: a generated wrapper knows exactly
/// which plugin it represents, and scanning the whole system here would pull
/// every installed OFX plugin into a live video process.
///
/// Returns nullptr with `error` set on failure. The returned effect has *not*
/// had init() called on it yet, so the caller can set a frame size first.
///
/// `context` picks the context to instantiate in
/// (default Filter, as before). When more than one bundle in the scanned
/// directory carries `identifier`, the one at `bundlePath` is now preferred over
/// the first match; `chosenBundle` (if given) reports which was used.
///
/// The Host the plugin talks to is created with the bundle's cache and lives as
/// long as the process: the caller cannot supply one, because HostSupport keeps
/// a global pointer to it that outlasts any one instance (see Catalog.cpp).
/// HostOptions are read when it is made, so set them before the first call.
std::unique_ptr< Effect > createEffect( const std::string& bundlePath,
										const std::string& identifier,
										std::string& error,
										const std::string& context = "OfxImageEffectContextFilter",
										std::string* chosenBundle = nullptr );

} // namespace ofxbridge
